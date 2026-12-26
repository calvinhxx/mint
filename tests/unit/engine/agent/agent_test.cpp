#include "agent/agent.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <algorithm>
#include <source_location>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
using namespace mint;
using mint::test::check;

void expect_failure(const Agent& agent, Session& session, const std::string& question,
                    std::source_location where = std::source_location::current()) {
    test::expect_error([&] { agent.ask(session, question); }, where);
}

ToolCall echo(const std::string& id) {
    return {id, "echo", {{"value", id}}};
}

ToolRegistry registry(int& runs) {
    ToolRegistry tools;
    tools.add({"echo", "Echo text", {{"value", ParameterType::String, "Text"}}},
              [&](const ToolArguments& args) {
                  ++runs;
                  return std::get<std::string>(args.at("value"));
              });
    return tools;
}

void batches() {
    Session session;
    int runs = 0;
    std::vector<std::string> events;
    Agent agent(registry(runs), [](const Turn& turn) -> ModelReply {
        check(turn.tools.size() == 1 && turn.tools.front().name == "echo");
        const auto& steps = turn.steps;
        if (steps.empty()) {
            turn.text_delta("check");
            turn.text_delta("ing");
            return {"checking", {echo("z"), {"bad", "echo", {{"value", false}}},
                                 {"unknown", "missing", {}}, echo("a")}, "opaque"};
        }
        const auto& first = steps[0];
        check(first.reply.replay == "opaque" && first.reply.text == "checking");
        check(first.results.size() == 4);
        for (std::size_t i = 0; i < 4; ++i) {
            const auto& result = first.results[i];
            check(result.call_id == first.reply.calls.at(i).id);
            check(result.failed == (i == 1 || i == 2));
            if (!result.failed) check(result.output == result.call_id);
        }
        if (steps.size() == 1) return {"", {echo("next")}, "second"};
        check(steps.size() == 2 && steps[1].results.size() == 1);
        check(steps[1].results.front().output == "next" && steps[1].reply.replay == "second");
        turn.text_delta("done");
        return {"done", {}, {}};
    }, {.progress = [&](const auto& text) { events.push_back(text); },
        .tool_started = [&](std::size_t step, const auto& call) {
            events.push_back(std::to_string(step) + call.id);
        },
        .tool_finished = [&](std::size_t step, const auto& call, const auto& result) {
            check(result.call_id == call.id);
            check(events.back() == std::to_string(step) + call.id);
            events.push_back(result.failed ? "failed" : result.output);
        }});

    TurnOptions options{.text_delta = [&](std::string_view text) { events.emplace_back(text); }};
    check(agent.ask(session, "first", options) == "done" && runs == 3);
    check(events == std::vector<std::string>{"check", "ing", "checking", "1z", "z", "1bad", "failed",
                                             "1unknown", "failed", "1a", "a", "2next", "next", "done"});
    check(session.history().size() == 2 && session.history().back().content == "done");
}

ToolCall files(std::string id, std::vector<ToolValue> paths) {
    return {std::move(id), "read_files", {{"paths", ToolBox<ToolArray>(ToolArray{std::move(paths)})}}};
}

void grouped_reads() {
    ToolRegistry tools;
    const Parameter path{"path", ParameterType::String, "Path"};
    tools.add({.name = "read_file", .description = "Read", .parameters = {path}, .reusable = true,
               .parallel = true, .delegatable = true, .target = ToolPath::Existing}, [](const auto& args) {
        const auto& name = std::get<std::string>(args.at("path"));
        if (name == "large") return std::string(9000, 'x');
        return name + " content";
    });
    int writes = 0;
    tools.add_write({"write", "Edit", {}}, [&](const auto&, const auto&) { ++writes; return "ok"; });
    const auto pair = files("two", {std::string("a"), std::string("b")});
    Session session;
    std::size_t workers = 0;
    Agent mixed(tools, [&](const Turn& turn) -> ModelReply {
        if (turn.steps.empty()) return {"", {pair, {"c", "read_file", {{"path", "c"}}}}, "replay"};
        const auto& step = turn.steps.back();
        if (turn.steps.size() == 1) {
            check(step.reply.replay == "replay" && step.results.size() == 2);
            check(step.results[0].call_id == "two" && step.results[1].call_id == "c");
            const auto& out = step.results[0].output;
            check(out.find("a content") < out.find("b content") && out.find("b content") != out.npos);
            return {"", {files("again", {std::string("b"), std::string("c")})}, {}};
        }
        check(turn.answer_only && step.results.size() == 1 && step.results[0].reused);
        check(step.reused_sources == std::vector<std::string>{"two", "c"});
        return {"ok", {}, {}};
    }, {.parallel_started = [&](auto, auto n) { workers = n; }}, {.max_calls = 6, .batch_reads = true});
    check(mixed.ask(session, "inspect") == "ok" && workers == 3);

    // A hidden second path may not borrow the verification slot or let an earlier write through.
    // 第二个路径不能挪用验收额度，也不能让前面的写入提前执行。
    tools.add_command({"check", "Check", {}}, [](const auto&, const auto&) { return "ok"; });
    Agent limited(tools, [&](const Turn&) -> ModelReply {
        return {"", {{"first", "write", {}}, pair}, {}};
    }, {}, {.max_calls = 3, .verification = ToolCall{"", "check", {}}, .batch_reads = true});
    expect_failure(limited, session, "over budget");
    check(writes == 0);

    Agent hooked(tools, [&](const Turn& turn) -> ModelReply {
        if (turn.steps.empty()) return {"", {pair, files("empty", {})}, {}};
        const auto& results = turn.steps.front().results;
        check(turn.answer_only && results.size() == 2 && results[0].failed && results[1].failed);
        check(results[0].output.find("a content") != std::string::npos);
        check(results[0].output.find("b content") == std::string::npos);
        check(turn.scoped_instructions.size() == 1);
        return {"partial", {}, {}};
    }, {}, {.max_calls = 3, .batch_reads = true});
    check(hooked.ask(session, "inspect", {
        .resolve_project = [](std::string_view name, bool) {
            check(name == "a");
            return ProjectRules{{"src/AGENTS.md", "Rule"}};
        },
        .pre_tool = [](const ToolCall& call) -> std::optional<std::string> {
            if (call.name == "read_file" && std::get<std::string>(call.arguments.at("path")) == "b")
                return "denied";
            return {};
        }}) == "partial");

    Agent truncated(tools, [](const Turn& turn) -> ModelReply {
        if (turn.steps.empty()) return {"", {files("first", {std::string("large"), std::string("a")})}, {}};
        const auto& result = turn.steps.back().results.at(0);
        if (turn.steps.size() == 1) {
            check(result.output.find("Truncated") != std::string::npos);
            return {"", {{"again", "read_file", {{"path", "large"}}}}, {}};
        }
        check(!result.reused && result.output.size() == 9000);
        return {"ok", {}, {}};
    }, {}, {.batch_reads = true});
    check(truncated.ask(session, "large") == "ok");
}

void scoped_events() {
    Session session;
    int runs = 0;
    std::vector<std::string> seen;
    Agent agent(registry(runs), [](const Turn& turn) -> ModelReply {
        if (turn.steps.empty()) return {"checking", {echo(turn.messages.back().content)}, {}};
        return {"done", {}, {}};
    }, {.progress = [&](const auto&) { seen.push_back("default"); },
        .tool_started = [&](auto, const auto& call) { seen.push_back(call.id); }});

    // An override replaces the entire observer set, including callbacks it leaves empty.
    // 单轮观察者会替换整组默认回调，包括未设置的回调。
    agent.ask(session, "first", {}, {.progress = [&](const auto& text) { seen.push_back(text); }});
    agent.ask(session, "second", {}, {.tool_finished = [&](auto, const auto&, const auto& result) {
        seen.push_back(result.output);
    }});
    agent.ask(session, "silent", {}, {});
    try {
        agent.ask(session, "abort", {}, {.tool_started = [](auto, const auto&) { throw Cancelled{}; }});
        throw std::logic_error("Expected observer cancellation");
    } catch (const Cancelled&) {}
    agent.ask(session, "fallback");
    check(seen == std::vector<std::string>{"checking", "second", "default", "fallback"});
    check(runs == 4 && session.history().size() == 8);
}

void cancellation() {
    Session session;
    session.remember("previous", "kept");
    std::string_view stop_at;
    bool stopped = false;
    int requests = 0, starts = 0, runs = 0;
    auto stop = [&](std::string_view event) {
        if (event == stop_at) stopped = true;
    };
    Agent agent(registry(runs), [&](const Turn& turn) -> ModelReply {
        ++requests;
        if (turn.messages.back().content == "retry") {
            check(!turn.text_delta && !turn.cancelled);
            return {"answer", {}, {}};
        }
        check(!turn.cancelled());
        if (turn.steps.empty()) {
            turn.text_delta("draft");
            return {"draft", {echo("x"), echo("y")}, {}};
        }
        turn.text_delta("answer");
        return {"answer", {}, {}};
    }, {.progress = [&](const auto&) { stop("progress"); },
        .tool_started = [&](auto, const auto& call) { ++starts; stop("start " + call.id); },
        .tool_finished = [&](auto, const auto& call, const auto&) { stop("finish " + call.id); }});

    TurnOptions options{.text_delta = stop, .cancelled = [&] { return stopped; }};
    auto interrupt = [&](std::string_view event, int expected_requests, int expected_starts, int expected_runs) {
        stop_at = event;
        stopped = event == "before";
        requests = starts = runs = 0;
        try {
            agent.ask(session, "cancel this", options);
            throw std::logic_error("Expected cancellation");
        } catch (const Cancelled&) {}
        check(requests == expected_requests && starts == expected_starts && runs == expected_runs);
        check(session.history().size() == 2 && session.history().back().content == "kept");
    };
    interrupt("before",   0, 0, 0);
    interrupt("draft",    1, 0, 0);
    interrupt("progress", 1, 0, 0);
    interrupt("start x",  1, 1, 0);
    interrupt("finish x", 1, 1, 1);
    interrupt("finish y", 1, 2, 2);
    interrupt("answer",   2, 2, 2);

    // The next request uses neither callback, even while the old cancellation flag is set.
    // 即使旧的取消标志仍然有效，下次提问也不会沿用这两个回调。
    check(stopped);
    check(agent.ask(session, "retry") == "answer" && session.history().size() == 4);
}

void cancel_running_tool() {
    Session session;
    session.remember("previous", "kept");
    int requests = 0, runs = 0, checks = 0, finished = 0;
    ToolRegistry tools;
    tools.add_cancellable({"scan", "Scan items", {}, true}, [&](const auto&, const auto& cancelled) {
        ++runs;
        for (int i = 0; i < 4; ++i) check_cancelled(cancelled);
        return "done";
    });
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        ++requests;
        if (turn.steps.empty()) return {"", {{"a", "scan", {}}, {"b", "scan", {}}}, {}};
        return {"unexpected", {}, {}};
    }, {.tool_finished = [&](auto, const auto&, const auto&) { ++finished; }});

    // Signal once inside the tool. A later poll cannot mask a swallowed exception.
    // 仅在工具执行期间发出一次取消信号，避免后续检查掩盖异常被吞掉的问题。
    try {
        agent.ask(session, "scan", {.cancelled = [&] { return runs > 0 && ++checks == 2; }});
        throw std::logic_error("Expected tool cancellation");
    } catch (const Cancelled&) {}
    check(requests == 1 && runs == 1 && checks == 2 && finished == 0);
    check(session.history().size() == 2 && session.history().back().content == "kept");
}

void limits() {
    Session session;
    int runs = 0;
    int attempts = 0;
    Agent agent(registry(runs), [&](const Turn& turn) -> ModelReply {
        const auto& test = turn.messages.back().content;
        const auto step = turn.steps.size();
        check(step < 8);
        check(turn.answer_only == (step == 7 || (test == "exact" && step == 2)));
        if (test == "duplicate") return {"", {echo("x"), echo("x")}, {}};
        if (test == "repeat") {
            if (!step) return {"", {echo("x")}, {}};
            return {"", {echo("y"), echo("x")}, {}};
        }
        if (test == "loop") return {"", {echo(std::to_string(++attempts))}, {}};
        if (step == 2) return {"done", {}, {}};
        ModelReply batch;
        for (int i = 0; i < 8; ++i)
            batch.calls.push_back(echo(std::to_string(step) + "-" + std::to_string(i)));
        if (step && test == "overflow") batch.calls.push_back(echo("17"));
        return batch;
    });
    expect_failure(agent, session, "duplicate");
    check(runs == 0);
    expect_failure(agent, session, "repeat");
    // The duplicate ID invalidates the entire second batch, including y.
    // 重复的调用 ID 使第二批调用全部失效，包括 y。
    check(runs == 1);
    runs = 0;
    expect_failure(agent, session, "overflow");
    check(runs == 8);
    runs = 0;
    check(agent.ask(session, "exact") == "done" && runs == 16);
    runs = 0;
    expect_failure(agent, session, "loop");
    // The eighth request must return an answer.
    // 第八次请求必须返回答案。
    check(attempts == 8 && runs == 7);
    check(session.history().size() == 2 && session.history().front().content == "exact");
}

void reuse() {
    Session session;
    int runs = 0;
    ToolRegistry tools;
    tools.add({"read", "Read a page", {{"page", ParameterType::Integer, "Page", std::int64_t{1}}}, true},
              [&](const auto&) { return std::to_string(++runs); });
    const ToolCall original{"first", "read", {}};
    const ToolCall same{"same", "read", {{"page", nullptr}}};
    const ToolCall another{"second", "read", {{"page", std::int64_t{2}}}};
    const AgentConfig config{.instructions = "Keep this prefix."};
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        check(turn.instructions == config.instructions);
        check(turn.answer_only == (turn.steps.size() == 2));
        if (turn.steps.empty()) return {"", {original, same, another}, {}};
        const auto& results = turn.steps.back().results;
        if (turn.steps.size() == 1) {
            check(results.size() == 3 && !results[0].reused && results[1].reused && !results[2].reused);
            check(results[1].call_id == "same" && results[1].output == "Reused result from call_id=first.");
            return {"", {{"again", "read", {{"page", std::int64_t{1}}}},
                         {"again2", "read", another.arguments}}, {}};
        }
        check(results.size() == 2 && results[0].reused && results[1].reused);
        check(results[0].output == "Reused result from call_id=first.");
        check(results[1].output == "Reused result from call_id=second.");
        return {"done", {}, {}};
    }, {}, config);
    check(agent.ask(session, "one") == "done" && runs == 2);
    check(agent.ask(session, "two") == "done" && runs == 4);

    // Even a reused call counts against the budget. Never run part of an oversized batch.
    // 复用调用也要占用额度。超出额度时整批拒绝。
    auto batch = [&](const Turn& turn) -> ModelReply {
        if (turn.steps.empty()) return {"", {original, same}, {}};
        check(turn.answer_only);
        return {"done", {}, {}};
    };
    Agent restricted(tools, batch, {}, {.max_calls = 1});
    expect_failure(restricted, session, "overflow");
    check(runs == 4);
    Agent exact(tools, batch, {}, {.max_calls = 2});
    check(exact.ask(session, "exact") == "done" && runs == 5);
}

void compacted_reads() {
    Session session;
    ToolRegistry tools;
    int runs = 0;
    tools.add({"read", "Read a page", {{"page", ParameterType::Integer, "Page"}}, true},
              [&](const auto&) { return std::to_string(++runs); });
    // Both IDs need the generic hint. They must still identify different cache entries.
    // 两个 ID 都需要使用通用复用提示，但仍须能区分各自的缓存项。
    const ToolCall first{"a\nunsafe", "read", {{"page", std::int64_t{1}}}};
    const ToolCall second{std::string(65, 'b'), "read", {{"page", std::int64_t{2}}}};
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        check(!turn.answer_only);
        if (turn.steps.empty()) return {"", {first, second}, {}};
        if (turn.steps.size() == 1) {
            turn.forget_result(first.id);
            return {"", {{"fresh", "read", first.arguments}, {"kept", "read", second.arguments}}, {}};
        }
        const auto& results = turn.steps.back().results;
        check(results.size() == 2 && !results[0].reused && results[0].output == "3");
        check(results[1].reused && results[1].reused_from == second.id);
        check(results[1].output == "Reused the earlier result for these arguments.");
        return {"done", {}, {}};
    });
    check(agent.ask(session, "read") == "done" && runs == 3);
}

void submission_checks() {
    Session session;
    session.remember("previous", "accepted");
    ToolRegistry tools;
    int checks = 0;
    tools.add_command({"verify", "Check", {}}, [&](const auto&, const auto&) -> std::string {
        ++checks;
        // An ordinary failure cannot trigger repair by imitating a process status in its text.
        // 普通错误不能靠在文本里伪造进程退出状态来触发修正。
        if (checks == 1) throw std::runtime_error("Exit code: 7");
        return "ok";
    });
    int requests = 0;
    const auto model = [&](const Turn& turn) -> ModelReply {
        ++requests;
        check(!turn.text_delta && turn.steps.empty());
        return {"candidate", {}, {}};
    };
    AgentConfig config{.verification = ToolCall{"", "verify", {}}};
    Agent agent(tools, model, {}, config);
    expect_failure(agent, session, "command unavailable");
    check(requests == 1 && checks == 1);

    TurnOptions invalid{.validate_output = [](auto) { return "invalid"; }};
    test::expect_error([&] { agent.ask(session, "bad output", invalid); });
    check(requests == 2 && checks == 1);
    bool cancelled = false;
    TurnOptions options{.text_delta = [](auto) { check(false); }, .cancelled = [&] { return cancelled; }};
    AgentEvents events{.tool_finished = [&](auto, const auto&, const auto&) { cancelled = true; }};
    try {
        agent.ask(session, "cancel", options, events);
        check(false);
    } catch (const Cancelled&) {}
    check(requests == 3 && checks == 2 && session.history().size() == 2);
    check(session.history().back().content == "accepted");
    check(agent.ask(session, "retry explicitly") == "candidate" && checks == 3);

    try {
        Agent invalid_agent({}, model, {}, config);
        check(false);
    } catch (const std::invalid_argument&) {}
    config.max_calls = 0;
    try {
        Agent invalid_agent(tools, model, {}, config);
        check(false);
    } catch (const std::invalid_argument&) {}
}

void schema_and_verification() {
    for (bool needs_fix : {false, true}) {
        Session session;
        ToolRegistry tools;
        int checks = 0, writes = 0;
        tools.add_command({"check", "Check", {}}, [&](const auto&, const auto&) {
            if (++checks == 1 && needs_fix) throw CommandFailed(1, "test failed");
            return "ok";
        });
        tools.add_write({"fix", "Fix", {}}, [&](const auto&, const auto&) {
            ++writes;
            return "fixed";
        });
        Agent agent(tools, [&](const Turn& turn) -> ModelReply {
            if (turn.steps.empty()) return {"invalid", {}, {}};
            check(turn.steps.front().feedback_kind == FeedbackKind::OutputSchema);
            if (turn.steps.size() == 1) return {"{}", {}, {}};
            check(needs_fix && turn.steps[1].feedback_kind == FeedbackKind::Verification);
            if (turn.steps.size() == 2) return {"", {{"repair", "fix", {}}}, {}};
            return {"{}", {}, {}};
        }, {}, {.verification = ToolCall{"", "check", {}}});
        TurnOptions options{.validate_output = [](auto text) -> std::optional<std::string> {
            if (text != "{}") return "expected object";
            return {};
        }, .output_repair_attempts = 1};
        check(agent.ask(session, "fix", options) == "{}");
        check(checks == (needs_fix ? 2 : 1) && writes == (needs_fix ? 1 : 0));
        check(session.history().size() == 2 && session.history().back().content == "{}");
    }
}

void user_guidance() {
    Session session;
    session.remember("earlier", "kept");
    std::string next = "inspect only";
    ToolRegistry tools;
    int reads = 0, writes = 0, checks = 0, hooks = 0;
    tools.add({"read", "Read text", {}}, [&](const auto&) {
        ++reads;
        next = "stop editing";
        return "evidence";
    });
    tools.add_write({"edit", "Edit", {}}, [&](const auto&, const auto&) { ++writes; return "edited"; });
    tools.add_command({"check", "Check", {}}, [&](const auto&, const auto&) { ++checks; return "ok"; });
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        check(turn.instructions.find("inspect only") == std::string::npos);
        if (turn.steps.empty()) {
            check(turn.messages.back().content.ends_with("inspect only"));
            return {"", {{"first", "read", {}}, {"stale", "edit", {}}}, {}};
        }
        const auto& first = turn.steps.front();
        check(first.notice.ends_with("stop editing") && first.feedback.empty());
        check(first.results.size() == 2 && first.results.front().output == "evidence");
        check(first.results.back().failed && first.results.back().call_id == "stale");
        if (turn.steps.size() == 1) {
            next = "/new";
            return {"outdated", {}, {}};
        }
        check(turn.steps.back().feedback_kind == FeedbackKind::UserGuidance);
        check(turn.steps.back().feedback.ends_with("/new"));
        return {"latest", {}, {}};
    }, {}, {.verification = ToolCall{"", "check", {}}});
    TurnOptions options{.pre_tool = [&](const auto&) { ++hooks; return std::nullopt; },
                        .take_guidance = [&] { return std::exchange(next, {}); }};
    check(agent.ask(session, "start", options) == "latest");
    check(reads == 1 && !writes && checks == 1 && hooks == 2);
    check(session.history().size() == 4 && session.history().front().content == "earlier");
    check(session.history()[2].content == "start\n\n[User guidance]\ninspect only"
                                          "\n\n[User guidance]\nstop editing\n\n[User guidance]\n/new");
}

void final_answer() {
    Session session;
    int runs = 0;
    AgentConfig config{.instructions = "Answer from evidence.", .max_steps = 2, .max_calls = 4};
    Agent agent(registry(runs), [&](const Turn& turn) -> ModelReply {
        if (!turn.answer_only) {
            check(turn.steps.empty() && turn.instructions == config.instructions);
            return {"", {echo("proof")}, {}};
        }
        check(turn.steps.size() == 1 && turn.instructions == config.instructions);
        return {turn.steps[0].results[0].output, {}, {}};
    }, {}, config);
    check(agent.ask(session, "question") == "proof" && runs == 1);
    check(session.history().back().content == "proof");

    for (AgentConfig limit : {AgentConfig{.max_steps = 1}, AgentConfig{.max_calls = 0}}) {
        Agent restricted(registry(runs), [](const Turn& turn) -> ModelReply {
            check(turn.answer_only && turn.steps.empty());
            return {"", {echo("must not run")}, {}};
        }, {}, limit);
        expect_failure(restricted, session, "ignored restriction");
        check(runs == 1 && session.history().size() == 2);
    }
    try {
        Agent invalid({}, {}, {}, {.max_steps = 0});
        throw std::logic_error("Zero model requests should be rejected");
    } catch (const std::invalid_argument&) {}
}

void lazy_project_rules() {
    // Embedded hosts may defer the entire chain until the first access, including the root.
    // 嵌入式宿主可以延迟到首次访问才提供完整规则链，包括根目录规则。
    ToolRegistry tools;
    int writes = 0;
    const Parameter path{"path", ParameterType::String, "Path"};
    tools.add({.name = "read", .description = "Inspect", .parameters = {path}, .target = ToolPath::Existing},
              [](const auto&) { return "text"; });
    tools.add_write({.name = "replace", .description = "Replace", .parameters = {path},
                     .target = ToolPath::Existing},
                    [&](const auto&, const auto&) { ++writes; return "ok"; });
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        const ToolArguments args{{"path", "file"}};
        if (turn.steps.empty()) return {"", {{"r", "read", args}, {"w", "replace", args}}, {}};
        check(turn.project_instructions == "root rule");
        if (turn.steps.size() == 1) {
            check(writes == 0 && turn.steps.front().results.at(1).failed);
            return {"", {{"retry", "replace", args}}, {}};
        }
        check(writes == 1 && !turn.steps.back().results.front().failed);
        return {"done", {}, {}};
    });
    Session session;
    check(agent.ask(session, "change", {.resolve_project = [](std::string_view, bool) {
        return ProjectRules{{"AGENTS.md", "root rule"}};
    }}) == "done");
}

void history() {
    Agent chat({}, [](const Turn& turn) -> ModelReply {
        const auto& messages = turn.messages;
        const auto& question = messages.back().content;
        if (question == "empty") return {" \t", {}, {}};
        if (question == "error") throw std::runtime_error("model failed");
        const auto current = std::stoul(question);
        check(messages.size() == 2 * current + 1);
        for (std::size_t i = 0; i < current; ++i) {
            const auto& user = messages[2 * i];
            const auto& reply = messages[2 * i + 1];
            check(user.role == "user" && user.content == std::to_string(i));
            check(reply.role == "assistant" && reply.content == "a" + user.content);
        }
        return {"a" + question, {}, {}};
    });
    Session first, second;
    for (int i = 0; i < 10; ++i) chat.ask(first, std::to_string(i));
    expect_failure(chat, first, "empty");
    expect_failure(chat, first, "error");
    check(chat.ask(second, "0") == "a0");
    check(chat.ask(first, "10") == "a10");
    first.clear();
    check(chat.ask(first, "0") == "a0");
    check(chat.ask(second, "1") == "a1");
}
} // namespace（匿名命名空间）

int main() {
    for (const auto* name : {"delegate_task", "update_plan"}) {
        ToolRegistry tools;
        tools.add({.name = name, .description = "Reserved", .parameters = {}, .delegatable = true},
                  [](const auto&) { return "read"; });
        try {
            Agent invalid(std::move(tools), {});
            check(false);
        } catch (const std::invalid_argument&) {}
    }
    ToolRegistry duplicate;
    duplicate.add({.name = "update_plan", .description = "Custom", .parameters = {}},
                  [](const auto&) { return "local"; });
    try {
        Agent invalid(std::move(duplicate), {}, {}, {.planning = true});
        check(false);
    } catch (const std::invalid_argument&) {}
    batches();
    grouped_reads();
    scoped_events();
    cancellation();
    cancel_running_tool();
    limits();
    reuse();
    compacted_reads();
    submission_checks();
    schema_and_verification();
    user_guidance();
    final_answer();
    lazy_project_rules();
    history();

    // Verify configurable max_subagents lifts the legacy 2-task cap for sequential delegation.
    // 验证可配置的 max_subagents 允许顺序委派超过原有的 2 个子任务上限。
    {
        int parent_step = 0;
        int child_calls = 0;
        Session session;
        ToolRegistry tools;
        Agent agent(std::move(tools), [&](const Turn& turn) -> ModelReply {
            if (turn.subagent) {
                ++child_calls;
                return {"child-" + std::to_string(turn.subagent_id), {}, {}};
            }
            ++parent_step;
            if (parent_step <= 3) {
                return {"", {{"d" + std::to_string(parent_step), "delegate_task",
                              {{"task", "question " + std::to_string(parent_step)}}}}, "[]"};
            }
            check(turn.steps.back().results.front().output == "child-3");
            return {"done", {}, {}};
        }, {}, {.max_steps = 12, .max_calls = 12, .delegation = true, .max_subagents = 3});
        check(agent.ask(session, "investigate three") == "done" && child_calls == 3);
    }

    // Verify pre_tool hooks preserve parallel reads and fire once per unique call ID.
    // 验证 pre_tool 钩子保留只读并发批处理，且每个调用 ID 仅触发一次钩子。
    {
        ToolRegistry tools;
        tools.add({.name = "read", .description = "Read", .parameters = {}, .parallel = true},
                  [](const auto&) { return "ok"; });
        std::vector<std::string> hooked_ids;
        std::size_t parallel_workers = 0;
        Session session;
        Agent agent(std::move(tools), [&](const Turn& turn) -> ModelReply {
            if (turn.steps.empty())
                return {"", {{"r1", "read", {}}, {"r2", "read", {}}, {"r3", "read", {}}}, {}};
            const auto& results = turn.steps.back().results;
            check(results.size() == 3 && !results[0].failed && !results[1].failed && results[2].failed);
            check(results[2].output.find("denied") != std::string::npos);
            return {"done", {}, {}};
        }, {}, {.max_parallel_reads = 4});
        TurnOptions opts{.pre_tool = [&](const ToolCall& call) -> std::optional<std::string> {
            hooked_ids.push_back(call.id);
            if (call.id == "r3") return "denied";
            return std::nullopt;
        }};
        AgentEvents events{.parallel_started = [&](auto, std::size_t workers) { parallel_workers = workers; }};
        check(agent.ask(session, "read three", opts, events) == "done");
        check(parallel_workers == 2);
        check(hooked_ids == std::vector<std::string>{"r1", "r2", "r3"});
    }

    // Verify tool traces exclude update_plan and load_skill and align with history_traces.
    // 验证工具轨迹排除 update_plan 和 load_skill，并与 history_traces 对齐。
    {
        ToolRegistry tools;
        tools.add({"read_file", "Read", {{"path", ParameterType::String, "Path"}}},
                  [](const auto&) { return "first line\nsecond line"; });
        Session session;
        Agent agent(std::move(tools), [](const Turn& turn) -> ModelReply {
            const auto& q = turn.messages.back().content;
            if (q == "first") {
                if (turn.steps.empty()) {
                    const ToolBox<ToolArray> steps(ToolArray{{ToolBox<ToolObject>(
                        ToolObject{{{"step", "Read"}, {"status", "in_progress"}}})}});
                    return {"", {{"p1", "update_plan", {{"steps", steps}}},
                                 {"s1", "load_skill", {{"name", "demo"}}},
                                 {"r1", "read_file", {{"path", "src/main.cpp"}}}}, {}};
                }
                return {"read done", {}, {}};
            }
            check(turn.history_traces.size() == 1 && turn.history_traces[0].size() == 1);
            const auto& t = turn.history_traces[0][0];
            check(t.name == "read_file" && t.target == "src/main.cpp" &&
                  !t.failed && t.summary.empty());
            return {"follow up done", {}, {}};
        }, {}, {.planning = true});
        TurnOptions opts{.skill_catalog = "Available skills:\n- demo: Demo skill\n",
                         .load_skill = [](std::string_view name) { return "Skill body for " + std::string(name); }};
        check(agent.ask(session, "first", opts) == "read done");
        check(session.tool_traces(0).size() == 1);
        check(agent.ask(session, "second") == "follow up done");
    }

    // Verify load_skill enforces the per-turn cap of 4 distinct skills and exposes skill_catalog.
    // 验证 load_skill 限制单轮最多加载 4 个不同技能并注入 skill_catalog。
    {
        Session session;
        Agent agent({}, [](const Turn& turn) -> ModelReply {
            check(turn.instructions.find("skill-catalog-marker") != std::string::npos);
            if (turn.steps.empty()) {
                return {"", {{"k1", "load_skill", {{"name", "s1"}}},
                             {"k2", "load_skill", {{"name", "s2"}}},
                             {"k3", "load_skill", {{"name", "s3"}}},
                             {"k4", "load_skill", {{"name", "s4"}}},
                             {"k5", "load_skill", {{"name", "s5"}}}}, {}};
            }
            const auto& results = turn.steps.back().results;
            check(results.size() == 5 && !results[3].failed && results[4].failed);
            check(results[4].output.find("At most 4 skills") != std::string::npos);
            return {"loaded", {}, {}};
        });
        TurnOptions opts{.skill_catalog = "skill-catalog-marker",
                         .load_skill = [](std::string_view name) { return std::string(name); }};
        check(agent.ask(session, "skills", opts) == "loaded");
    }

    // Verify ContextLengthExceeded compacts history and retries once, then propagates on repeat failure.
    // 验证 ContextLengthExceeded 触发一次历史压缩并重试，再次失败时继续向上抛出。
    {
        Session session;
        session.remember("q1", "a1");
        session.remember("q2", "a2");
        session.remember("q3", "a3");
        int calls = 0;
        std::string progress;
        Agent agent({}, [&](const Turn& turn) -> ModelReply {
            ++calls;
            if (calls == 1) {
                check(turn.messages.size() == 7);
                throw ContextLengthExceeded("too long");
            }
            check(turn.messages.size() == 3 && turn.summary.exchanges() == 2);
            return {"recovered", {}, {}};
        }, {.progress = [&](const std::string& msg) { progress = msg; }});
        check(agent.ask(session, "q4") == "recovered" && calls == 2);
        check(progress.find("compacting history") != std::string::npos);

        session.remember("q5", "a5");
        int repeat_calls = 0;
        Agent failing({}, [&](const Turn&) -> ModelReply {
            ++repeat_calls;
            throw ContextLengthExceeded("still too long");
        });
        test::expect_error([&] { static_cast<void>(failing.ask(session, "q6")); });
        check(repeat_calls == 2);
    }

    // An exhausted profile cannot trigger compaction or consume a second request.
    // 配置额度耗尽时不能触发压缩或再发一次请求。
    {
        Session session;
        session.remember("q1", "a1");
        session.remember("q2", "a2");
        int attempts = 0;
        Agent agent({}, [&](const Turn& turn) -> ModelReply {
            check(turn.answer_only && turn.messages.size() == 5);
            ++attempts;
            throw ContextLengthExceeded("last slot");
        });
        TurnOptions options;
        options.active_agent.emplace().max_steps = 1;
        check(test::expect_error([&] { agent.ask(session, "q3", options); }) == "last slot");
        check(attempts == 1 && session.history().size() == 4 && !session.summary().exchanges());
    }

    // Delegation must leave a final answer inside the parent's narrower profile budget.
    // 委派必须在主代理配置收紧后的预算内保留最终作答额度。
    {
        Session session;
        int requests = 0;
        Agent agent({}, [&](const Turn& turn) -> ModelReply {
            ++requests;
            check(!turn.subagent);
            if (requests == 1) return {"", {{"job", "delegate_task", {{"task", "inspect"}}}}, {}};
            check(turn.steps.back().results.front().failed);
            return {"finished", {}, {}};
        }, {}, {.max_steps = 10, .delegation = true});
        TurnOptions options;
        options.active_agent.emplace().max_steps = 3;
        check(agent.ask(session, "limited", options) == "finished" && requests == 2);
    }

    // Verify directory rules discovered after step 0 go into dynamic_instructions instead of scoped_instructions.
    // 验证第 0 步之后动态发现的目录规则写入 dynamic_instructions 而非 scoped_instructions。
    {
        ToolRegistry tools;
        tools.add({.name = "read", .description = "Read",
                   .parameters = {{"path", ParameterType::String, "Path"}}, .target = ToolPath::Existing},
                  [](const auto&) { return "ok"; });
        Session session;
        Agent agent(std::move(tools), [](const Turn& turn) -> ModelReply {
            if (turn.steps.empty()) return {"", {{"r0", "read", {{"path", "a.cpp"}}}}, {}};
            if (turn.steps.size() == 1) {
                check(turn.dynamic_instructions.empty());
                return {"", {{"r1", "read", {{"path", "sub/b.cpp"}}}}, {}};
            }
            check(turn.scoped_instructions.empty() && turn.dynamic_instructions.size() == 1);
            check(turn.dynamic_instructions[0].path == "sub/AGENTS.md");
            return {"done", {}, {}};
        });
        TurnOptions opts{.resolve_project = [](std::string_view path, bool) -> ProjectRules {
            if (path == "sub/b.cpp") return {{"sub/AGENTS.md", "Subdir convention"}};
            return {};
        }};
        check(agent.ask(session, "inspect", opts) == "done");
    }

    // Verify stop_hook blocks once with FeedbackKind::StopHook and accepts the revised answer.
    // 验证 stop_hook 首次阻止时回传 FeedbackKind::StopHook，并在修订后放行。
    {
        Session session;
        int checks = 0;
        std::string progress;
        Agent agent({}, [](const Turn& turn) -> ModelReply {
            if (turn.steps.empty()) {
                check(turn.messages.back().content.starts_with("[Hook note]\nCheck formatting.\n\n"));
                check(turn.instructions.find("Check formatting.") == std::string::npos);
                return {"draft", {}, {}};
            }
            const auto& step = turn.steps.back();
            check(step.feedback_kind == FeedbackKind::StopHook);
            check(step.feedback.find("Include summary.") != std::string::npos);
            check(step.feedback.find("Extra note.") != std::string::npos);
            return {"revised", {}, {}};
        });
        TurnOptions opts{
            .stop_hook = [&](std::string_view answer) -> HookDecision {
                if (++checks == 1) {
                    check(answer == "draft");
                    return {.block = true, .reason = "Include summary.", .system_message = "Extra note."};
                }
                check(answer == "revised");
                return {};
            },
            .stop_hook_attempts = 1,
            .hook_system_message = "Check formatting."};
        AgentEvents events{.progress = [&](const std::string& msg) { progress = msg; }};
        check(agent.ask(session, "report", opts, events) == "revised" && checks == 2);
        check(progress == "Stop hook requested revision.");
        check(session.history().size() == 2 && session.history().front().content == "report" &&
              session.history().back().content == "revised");
    }

    // Verify stop_hook exhaustion throws "Blocked by stop hook: ...".
    // 验证 stop_hook 重试耗尽后抛出 "Blocked by stop hook: ..."。
    {
        Session session;
        int requests = 0;
        Agent agent({}, [&](const Turn&) -> ModelReply {
            ++requests;
            return {"still bad", {}, {}};
        });
        TurnOptions opts{
            .stop_hook = [](std::string_view) -> HookDecision {
                return {.block = true, .reason = "Tests still missing."};
            },
            .stop_hook_attempts = 1};
        bool threw = false;
        try {
            static_cast<void>(agent.ask(session, "ship", opts));
        } catch (const std::runtime_error& err) {
            threw = std::string(err.what()).find("Blocked by stop hook: Tests still missing.") != std::string::npos;
        }
        check(threw && requests == 2 && session.history().empty());
    }

    // Verify active_agent narrows tools without escalating write/command permissions.
    // 验证 active_agent 仅收窄工具集，绝不提升写入或命令权限。
    {
        ToolRegistry tools;
        tools.add({.name = "read_file", .description = "Read", .parameters = {}, .delegatable = true},
                  [](const auto&) { return "ok"; });
        tools.add({.name = "grep_files", .description = "Grep", .parameters = {}, .delegatable = true},
                  [](const auto&) { return "match"; });
        tools.add_write({"write_file", "Write", {}}, [](const auto&, const auto&) { return "wrote"; });
        Session session;
        Agent agent(std::move(tools), [](const Turn& turn) -> ModelReply {
            check(turn.tools.size() == 1 && turn.tools.front().name == "read_file");
            check(turn.instructions.find("Focus only on headers.") != std::string::npos);
            if (turn.steps.empty()) {
                return {"", {{"bad", "grep_files", {}}, {"good", "read_file", {}}}, {}};
            }
            const auto& results = turn.steps.back().results;
            check(results.size() == 2 && results[0].failed && !results[1].failed);
            return {"narrowed", {}, {}};
        });
        TurnOptions opts{
            .allow_write_tools = false,
            .active_agent = AgentProfile{
                .name = "reader",
                .source = "project",
                .instructions = "Focus only on headers.",
                .tools = {"read_file", "write_file"}}};
        check(agent.ask(session, "inspect", opts) == "narrowed");
    }

    // Verify delegate_task exposes agent only when agent_profiles is non-empty, narrows child tools,
    // rejects unknown profiles, injects child instructions, and enforces profile max_steps.
    // 验证 delegate_task 仅在 agent_profiles 非空时暴露 agent 参数，并落实工具收窄、未知配置拒绝、指令注入和 max_steps 上限。
    {
        ToolRegistry tools;
        tools.add({.name = "read_file", .description = "Read", .parameters = {}, .delegatable = true},
                  [](const auto&) { return "data"; });
        tools.add({.name = "grep_files", .description = "Grep", .parameters = {}, .delegatable = true},
                  [](const auto&) { return "hit"; });
        tools.add_write({"write_file", "Write", {}}, [](const auto&, const auto&) { return "wrote"; });
        Session session;
        int child_requests = 0;
        Agent agent(std::move(tools), [&](const Turn& turn) -> ModelReply {
            if (turn.subagent) {
                ++child_requests;
                check(turn.tools.size() == 1 && turn.tools.front().name == "read_file");
                check(turn.instructions.find("Check contracts only.") != std::string::npos);
                // With max_steps=1, the child's first request must already be answer_only.
                // 当 max_steps=1 时，子代理首个请求必须为 answer_only。
                check(turn.answer_only);
                return {"child report", {}, {}};
            }
            const auto delegate = std::ranges::find(turn.tools, "delegate_task", &ToolSpec::name);
            check(delegate != turn.tools.end());
            const bool has_agent_param =
                std::ranges::find(delegate->parameters, "agent", &Parameter::name) != delegate->parameters.end();
            if (turn.messages.back().content == "plain") {
                check(!has_agent_param);
                check(turn.instructions.find("Available custom agents") == std::string::npos);
                return {"plain done", {}, {}};
            }
            check(has_agent_param);
            check(turn.instructions.find("Available custom agents") != std::string::npos);
            check(turn.instructions.find("- reviewer (project): Review code") != std::string::npos);
            if (turn.steps.empty()) {
                return {"", {{"d1", "delegate_task", {{"task", "Inspect"}, {"agent", "missing"}}},
                             {"d2", "delegate_task", {{"task", "Inspect"}, {"agent", "reviewer"}}}}, {}};
            }
            const auto& results = turn.steps.back().results;
            check(results.size() == 2 && results[0].failed &&
                  results[0].output.find("Unknown agent profile: missing") != std::string::npos);
            check(!results[1].failed && results[1].output == "child report");
            return {"profiled done", {}, {}};
        }, {}, {.max_steps = 12, .max_calls = 12, .delegation = true, .max_subagents = 3});

        check(agent.ask(session, "plain") == "plain done");
        TurnOptions profiled{.agent_profiles = {{
            .name = "reviewer",
            .source = "project",
            .description = "Review code",
            .instructions = "Check contracts only.",
            .tools = {"read_file", "write_file"},
            .max_steps = 1}}};
        check(agent.ask(session, "with profile", profiled) == "profiled done" && child_requests == 1);
    }

    // Verify dynamic build_instructions and read_files follow live allow_write_tools / allow_command_tools toggles.
    // 验证动态 build_instructions 与 read_files 随每轮 allow_write_tools / allow_command_tools 切换同步更新。
    {
        ToolRegistry tools;
        tools.add({"read_file", "Read a file.", {{"path", ParameterType::String, "Path."}}},
                  [](const ToolArguments&) { return "body"; });
        tools.add_write({"edit_file", "Edit a file.", {{"path", ParameterType::String, "Path."}}},
                        [](const ToolArguments&, const auto&) { return "edited"; });
        tools.add_command({"run_command", "Run a command.", {{"command", ParameterType::String, "Cmd."}}},
                          [](const ToolArguments&, const auto&) { return "ran"; });
        AgentConfig config;
        config.planning = true;
        config.build_instructions = [](bool allow_write, bool allow_command) -> std::string {
            return std::string("caps:write=") + (allow_write ? "on" : "off") +
                   ",cmd=" + (allow_command ? "on" : "off") + ".";
        };
        Session session;
        Agent agent(std::move(tools), [](const Turn& turn) -> ModelReply {
            const bool has_read_files =
                std::ranges::find(turn.tools, "read_files", &ToolSpec::name) != turn.tools.end();
            const bool has_edit =
                std::ranges::find(turn.tools, "edit_file", &ToolSpec::name) != turn.tools.end();
            const bool has_cmd =
                std::ranges::find(turn.tools, "run_command", &ToolSpec::name) != turn.tools.end();
            const auto& prompt = turn.messages.back().content;
            if (prompt == "readonly") {
                check(turn.instructions.find("caps:write=off,cmd=off.") != std::string::npos);
                check(turn.instructions.find("update_plan") != std::string::npos);
                check(!has_edit && !has_cmd && !has_read_files);
                // A stale model response must not be able to invoke a disabled handler.
                // 过期的模型响应也不能调用已停用的处理器。
                if (turn.steps.empty())
                    return {"", {{"disabled-edit", "edit_file", {{"path", "a"}}},
                                 {"disabled-command", "run_command", {{"command", "test"}}}}, {}};
                const auto& results = turn.steps.back().results;
                check(results.size() == 2 && results[0].failed && results[1].failed);
            } else if (prompt == "edit-enabled") {
                check(turn.instructions.find("caps:write=on,cmd=off.") != std::string::npos);
                check(has_edit && !has_cmd && has_read_files);
            } else if (prompt == "both-enabled") {
                check(turn.instructions.find("caps:write=on,cmd=on.") != std::string::npos);
                check(has_edit && has_cmd && has_read_files);
            }
            return {"ok", {}, {}};
        }, {}, std::move(config));

        TurnOptions ro{.allow_write_tools = false, .allow_command_tools = false};
        check(agent.ask(session, "readonly", ro) == "ok");
        TurnOptions edit_only{.allow_write_tools = true, .allow_command_tools = false};
        check(agent.ask(session, "edit-enabled", edit_only) == "ok");
        TurnOptions both{.allow_write_tools = true, .allow_command_tools = true};
        check(agent.ask(session, "both-enabled", both) == "ok");
    }

    // Verify ToolTrace captures write/command first-line summaries and move_file targets without command arguments while keeping read_file summary empty.
    // 验证 ToolTrace 为写/命令工具记录首行状态摘要、补齐 move_file 目标并隐藏命令参数，同时保持 read_file 摘要为空。
    {
        ToolRegistry tools;
        tools.add({"read_file", "Read.", {{"path", ParameterType::String, "Path."}}},
                  [](const ToolArguments&) { return "secret file body\nline2"; });
        tools.add_write({"edit_file", "Edit.", {{"path", ParameterType::String, "Path."}}},
                        [](const ToolArguments&, const auto&) { return "Applied 2 replacements.\nextra details"; });
        tools.add_write({"move_file", "Move.",
                         {{"from", ParameterType::String, "From."}, {"to", ParameterType::String, "To."}}},
                        [](const ToolArguments&, const auto&) { return "Moved a.cpp to b.cpp."; });
        tools.add_command({"run_command", "Run.", {{"command", ParameterType::String, "Cmd."}}},
                          [](const ToolArguments&, const auto&) { return "Exit code: 0\nprivate stdout line"; });
        Session session;
        Agent agent(std::move(tools), [](const Turn& turn) -> ModelReply {
            if (turn.steps.empty()) {
                return {"", {{"t1", "read_file", {{"path", "a.cpp"}}},
                             {"t2", "edit_file", {{"path", "a.cpp"}}},
                             {"t3", "move_file", {{"from", "a.cpp"}, {"to", "b.cpp"}}},
                             {"t4", "run_command", {{"command", "ctest --token private-value"}}}}, {}};
            }
            return {"done", {}, {}};
        });
        check(agent.ask(session, "work") == "done");
        const auto traces = session.tool_traces(0);
        check(traces.size() == 4);
        check(traces[0].name == "read_file" && traces[0].target == "a.cpp" && traces[0].summary.empty());
        check(traces[1].name == "edit_file" && traces[1].target == "a.cpp" &&
              traces[1].summary == "Applied 2 replacements.");
        check(traces[2].name == "move_file" && traces[2].target == "a.cpp -> b.cpp" &&
              traces[2].summary == "Moved a.cpp to b.cpp.");
        check(traces[3].name == "run_command" && traces[3].target == "ctest" &&
              traces[3].summary == "Exit code: 0");
    }

    // Verify ask_user forwards questions/options, enforces the 3-call cap, omits traces, and stays hidden in plan/subagent turns.
    // 验证 ask_user 传递问题与选项、限制每轮最多 3 次、不写入轨迹，且在规划模式与子代理中保持隐藏。
    {
        Session session;
        int asked = 0;
        Agent agent({}, [&](const Turn& turn) -> ModelReply {
            const bool has_ask =
                std::ranges::find(turn.tools, "ask_user", &ToolSpec::name) != turn.tools.end();
            if (turn.subagent) {
                check(!has_ask);
                return {"child ok", {}, {}};
            }
            if (turn.messages.back().content == "plan") {
                check(!has_ask);
                return {"plan ok", {}, {}};
            }
            check(has_ask);
            if (turn.steps.empty()) {
                ToolArray opts;
                opts.items = {ToolValue{std::string("SQLite")}, ToolValue{std::string("Postgres")}};
                return {"", {{"bad-question", "ask_user", {{"question", "Bad\nprompt"}}},
                             {"q1", "ask_user", {{"question", "Which DB?"}, {"options", ToolBox<ToolArray>(opts)}}},
                             {"q2", "ask_user", {{"question", "Port?"}}},
                             {"q3", "ask_user", {{"question", "TLS?"}}},
                             {"q4", "ask_user", {{"question", "One too many?"}}}}, {}};
            }
            const auto& results = turn.steps.back().results;
            check(results.size() == 5 && results[0].failed);
            check(!results[1].failed && results[1].output.find("SQLite") != std::string::npos);
            check(!results[2].failed && results[2].output.find("free-text") != std::string::npos);
            check(!results[3].failed);
            check(results[4].failed && results[4].output.find("At most 3") != std::string::npos);
            return {"clarified", {}, {}};
        }, {}, {.max_steps = 8, .max_calls = 16, .delegation = true});
        TurnOptions opts{
            .ask_user = [&](const UserQuestion& q, const std::function<bool()>&) -> std::string {
                ++asked;
                if (!q.options.empty()) return q.options.front();
                return "free-text";
            }};
        check(agent.ask(session, "build app", opts) == "clarified" && asked == 3);
        check(session.tool_traces(0).empty());

        TurnOptions plan_opts = opts;
        plan_opts.mode = TaskMode::Plan;
        check(agent.ask(session, "plan", plan_opts) == "plan ok");
    }
}
