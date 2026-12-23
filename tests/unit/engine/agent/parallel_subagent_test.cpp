#include "agent/agent.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>

namespace {
using namespace mint;
using namespace std::chrono_literals;

using mint::test::check;

void wait_for(auto ready) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ready()) {
        check(std::chrono::steady_clock::now() < deadline, "Timed out waiting for a sibling or cancellation");
        std::this_thread::sleep_for(1ms);
    }
}

ToolCall job(const std::string& id) {
    return {id, "delegate_task", {{"task", id}}};
}

const ToolSpec probe{.name = "probe", .description = "Read evidence", .parameters = {},
                     .reusable = true, .parallel = true, .delegatable = true};
const ToolCall read_evidence{"read", "probe", {}};

void overlap(std::size_t steps, std::size_t calls, bool scoped = false) {
    const auto caller = std::this_thread::get_id();
    const auto on_caller = [&] {
        check(std::this_thread::get_id() == caller, "A callback left the caller thread");
    };
    std::atomic<int> requests{}, reads{};
    std::atomic<bool> first_started{}, second_done{};
    std::vector<std::string> started, finished;
    std::vector<std::size_t> entered, returned;
    int groups = 0;
    AgentEvents events;
    events.parallel_subagents_started = [&] {
        on_caller();
        ++groups;
    };
    events.tool_started = [&](auto, const ToolCall& call) {
        on_caller();
        started.push_back(call.id);
    };
    events.tool_finished = [&](auto, const ToolCall& call, const ToolResult& result) {
        on_caller();
        check(result.call_id == call.id, "Completion mismatched its tool");
        finished.push_back(call.id);
    };
    events.subagent_started = [&](auto id) {
        on_caller();
        entered.push_back(id);
    };
    events.subagent_finished = [&](auto id, auto used_steps, auto used_calls) {
        on_caller();
        check(used_steps == 2 && used_calls == 1, "Child usage was not isolated");
        returned.push_back(id);
    };
    ToolRegistry tools;
    tools.add(probe, [&](const auto&) { ++reads; return "evidence"; });
    const std::vector<ToolCall> batch{job("z"), job("a"), job("extra"), job("last")};
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        ++requests;
        check(turn.project_instructions == "project convention" &&
              turn.instructions.find("project convention") == std::string::npos,
              "Project guidance was lost or promoted to a trusted instruction");
        if (!turn.subagent) {
            on_caller();
            check(!turn.parallel_subagent && !turn.subagent_id, "Parent adopted a child's identity");
            if (turn.steps.empty()) return {"", batch, {}};
            check(turn.answer_only == (steps == 6 || calls == 6), "Parent quota was miscounted");
            const auto& results = turn.steps.at(0).results;
            check(results.size() == batch.size(), "Missing delegation results");
            for (std::size_t i = 0; i < batch.size(); ++i) {
                check(results[i].call_id == batch[i].id && results[i].failed == (i >= 2),
                      "Reordered reports or started a second pair");
                if (i < 2) check(results[i].output == batch[i].id, "Report came from the wrong worker");
            }
            return {"done", {}, {}};
        }
        check(turn.messages.size() == 1 && !turn.text_delta && turn.tools.size() == 1 &&
              turn.tools.front().name == "probe", "Child inherited parent state or tools");
        const auto& task = turn.messages.front().content;
        check(task == "z" || task == "a", "Too many children");
        check(turn.parallel_subagent && turn.subagent_id == (task == "z" ? 1u : 2u),
              "Child lost its assigned slot");
        if (turn.steps.empty()) {
            check(!turn.answer_only, "No allowance for the child's read");
            // Hold the first request until the second worker has reached its answer.
            // 暂停首个请求，直到第二个子代理进入作答阶段。
            if (task == "z") {
                first_started = true;
                wait_for([&] { return second_done.load(); });
            } else {
                wait_for([&] { return first_started.load(); });
            }
            return {"", {read_evidence}, {}};
        }
        check(turn.steps.at(0).results.at(0).output == "evidence", "Child lost its own read");
        if (steps == 6 || calls == 6) check(turn.answer_only, "Child exceeded its share of the quota");
        if (task == "a") second_done = true;
        return {task, {}, {}};
    }, scoped ? AgentEvents{} : events,
       {.max_steps = steps, .max_calls = calls, .delegation = true, .parallel_subagents = true});

    Session session;
    session.remember("old", "history");
    const TurnOptions options{.text_delta = [&](auto) { on_caller(); },
                              .cancelled = [&] { on_caller(); return false; },
                              .project_instructions = "project convention"};
    const auto answer = scoped ? agent.ask(session, "inspect", options, events)
                               : agent.ask(session, "inspect", options);
    check(answer == "done" && groups == 1, "Missing parent answer or parallel group event");
    check(requests == 6 && reads == 2 && session.history().size() == 4, "Unexpected requests or reads");
    check(started == std::vector<std::string>{"z", "a", "extra", "last"} && finished == started,
          "Tool events changed order");
    check(entered == std::vector<std::size_t>{1, 2} && returned == entered, "Child events changed order");
}

void serial(std::size_t steps, std::size_t calls, const std::vector<ToolCall>& batch, std::size_t limit = 2) {
    const auto caller = std::this_thread::get_id();
    std::vector<std::string> order;
    ToolRegistry tools;
    tools.add({"barrier", "Serial read", {}}, [&](const auto&) {
        check(std::this_thread::get_id() == caller, "Serial handler ran on a worker");
        order.push_back("barrier");
        return "barrier";
    });
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        check(std::this_thread::get_id() == caller && !turn.parallel_subagent,
              "Ineligible pair started in parallel");
        if (turn.subagent) {
            const auto& task = turn.messages.at(0).content;
            order.push_back(task);
            return {task, {}, {}};
        }
        if (turn.steps.empty()) return {"", batch, {}};
        const auto& results = turn.steps.at(0).results;
        check(results.size() == batch.size(), "Serial fallback lost a result");
        std::vector<std::string> expected;
        for (std::size_t i = 0; i < batch.size(); ++i) {
            const auto& id = batch[i].id;
            const bool invalid = id == "bad" || id == "extra";
            check(results[i].call_id == id && results[i].failed == invalid, "Wrong serial result");
            if (!invalid) expected.push_back(id);
        }
        check(order == expected, "Serial fallback ran the wrong tools");
        return {"done", {}, {}};
    }, {}, {.max_steps = steps, .max_calls = calls, .delegation = true,
            .max_subagents = limit, .parallel_subagents = true});
    Session session;
    check(agent.ask(session, "inspect") == "done", "Serial fallback failed");
}

void check_delegation_policy() {
    int before = 0, after = 0;
    Agent agent({}, [](const Turn& turn) -> ModelReply {
        check(!turn.subagent, "A rejected delegation reached a child");
        if (turn.steps.empty()) return {"", {job("one"), job("two")}, {}};
        return {"done", {}, {}};
    }, {}, {.delegation = true, .parallel_subagents = true});
    Session session;
    agent.ask(session, "check", {
        .pre_tool = [&](const ToolCall&) { ++before; return std::optional<std::string>("rejected"); },
        .post_tool = [&](const ToolCall&, const ToolResult& result) {
            check(result.failed && result.output.find("rejected") != std::string::npos, "Hook lost denied result");
            ++after;
        }});
    check(before == 2 && after == 2, "Delegation skipped a parent hook");
}

void check_cancelled_usage() {
    auto board = std::make_shared<TaskBoard>();
    ToolRegistry tools;
    tools.add(probe, [](const auto&) { return "evidence"; });
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        if (turn.subagent) {
            if (turn.steps.empty()) return {"", {read_evidence}, {}};
            check(board->cancel_task(1), "Child disappeared before cancellation");
            return {"ignored", {}, {}};
        }
        if (turn.steps.empty()) return {"", {job("one")}, {}};
        check(turn.answer_only && turn.steps.front().results.front().failed, "Cancelled steps were refunded");
        return {"done", {}, {}};
    }, {}, {.max_steps = 4, .delegation = true});
    Session session;
    check(agent.ask(session, "cancel", {.task_board = board}) == "done", "Targeted cancellation failed");
    const auto task = board->snapshot().at(0);
    check(task.state == TaskState::Cancelled && task.requests == 2 && task.calls == 1, "Lost partial task usage");
}

enum class Stop { Caller, Failure, ToolLimit };

void interrupt(Stop source) {
    const auto caller = std::this_thread::get_id();
    std::atomic<int> entered{}, stopped{}, requests{}, ran{}, published{};
    std::atomic<bool> wrong_thread{}, signalled{};
    ToolRegistry tools;
    tools.add(probe, [&](const auto&) { ++ran; return "unexpected"; });
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        ++requests;
        if (!turn.subagent) return {"", {job("waiting"), job("failing"), read_evidence}, {}};
        ++entered;
        wait_for([&] { return entered == 2; });
        if (turn.messages.at(0).content == "failing") {
            if (source == Stop::Failure) throw std::runtime_error("child fault");
            if (source == Stop::ToolLimit) return {"", {read_evidence, {"again", "probe", {}}}, {}};
        }
        wait_for([&] { return turn.cancelled && turn.cancelled(); });
        ++stopped;
        throw Cancelled{};
    }, {.tool_finished = [&](auto, const auto&, const auto&) { ++published; }},
       {.max_steps = 6, .max_calls = 5, .delegation = true, .parallel_subagents = true});
    Session session;
    session.remember("previous", "kept");
    TurnOptions options;
    if (source == Stop::Caller) {
        // A single positive poll must cancel both workers.
        // 一次有效的取消信号必须使两个工作线程都停止。
        options.cancelled = [&] {
            if (std::this_thread::get_id() != caller) wrong_thread = true;
            return entered == 2 && !signalled.exchange(true);
        };
    }
    bool propagated = false;
    try {
        agent.ask(session, "stop", options);
    } catch (const Cancelled&) {
        propagated = source == Stop::Caller;
    } catch (const std::runtime_error& error) {
        const std::string_view message(error.what());
        propagated = (source == Stop::Failure && message == "child fault") ||
                     (source == Stop::ToolLimit && message.starts_with("Tool call limit"));
    }
    check(propagated && !wrong_thread, "Lost the original error or polled cancellation on a worker");
    check(requests == 3 && stopped == (source == Stop::Caller ? 2 : 1), "Sibling did not stop promptly");
    check(!ran && !published && session.history().size() == 2 && session.history().back().content == "kept",
          "Interrupted delegation ran another tool, published results or changed history");
}

void overlap_four() {
    std::atomic<int> arrived{};
    std::atomic<bool> released{};
    std::vector<std::size_t> started_ids, finished_ids;
    ToolRegistry tools;
    tools.add(probe, [](const auto&) { return "ev"; });
    const std::vector<ToolCall> batch{job("t1"), job("t2"), job("t3"), job("t4")};
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        if (!turn.subagent) {
            if (turn.steps.empty()) return {"", batch, {}};
            const auto& results = turn.steps.at(0).results;
            check(results.size() == 4, "Missing 4-way results");
            for (std::size_t i = 0; i < 4; ++i)
                check(!results[i].failed && results[i].output == batch[i].id, "Wrong 4-way report order");
            return {"done4", {}, {}};
        }
        check(turn.parallel_subagent && turn.parallel_group_size == 4 && turn.parallel_slot == turn.subagent_id - 1,
              "Invalid 4-way slot metadata");
        if (turn.steps.empty()) {
            if (++arrived == 4) released = true;
            wait_for([&] { return released.load(); });
            return {"", {read_evidence}, {}};
        }
        return {turn.messages.front().content, {}, {}};
    }, {
        .subagent_started = [&](std::size_t id) { started_ids.push_back(id); },
        .subagent_finished = [&](std::size_t id, auto, auto) { finished_ids.push_back(id); },
    }, {.max_steps = 12, .max_calls = 16, .max_parallel_reads = 4,
        .delegation = true, .max_subagents = 4, .parallel_subagents = true});
    Session session;
    check(agent.ask(session, "four") == "done4", "4-way delegation failed");
    check(started_ids == std::vector<std::size_t>({1, 2, 3, 4}) && finished_ids == started_ids,
          "4-way subagent events out of order");
}

void two_batches() {
    int groups = 0;
    ToolRegistry tools;
    tools.add(probe, [](const auto&) { return "ev"; });
    Agent agent(tools, [](const Turn& turn) -> ModelReply {
        if (!turn.subagent) {
            if (turn.steps.empty()) return {"", {job("a1"), job("a2")}, {}};
            if (turn.steps.size() == 1) return {"", {job("b1"), job("b2")}, {}};
            check(turn.steps[1].results[0].output == "b1" && turn.steps[1].results[1].output == "b2",
                  "Second parallel batch returned wrong results");
            return {"done2x2", {}, {}};
        }
        check(turn.parallel_subagent && turn.parallel_group_size == 2, "Second batch did not run in parallel");
        return {turn.messages.front().content, {}, {}};
    }, {.parallel_subagents_started = [&] { ++groups; }},
       {.max_steps = 14, .max_calls = 16, .max_parallel_reads = 4,
        .delegation = true, .max_subagents = 4, .parallel_subagents = true});
    Session session;
    check(agent.ask(session, "batches") == "done2x2" && groups == 2, "Expected 2 parallel batches");
}
} // namespace（匿名命名空间）

int main() {
    overlap(6, 12);
    overlap(12, 6);
    overlap(12, 12, true);
    overlap_four();
    two_batches();
    const ToolCall barrier{"barrier", "barrier", {}};
    const ToolCall invalid{"bad", "delegate_task", {{"task", std::string(" ")}}};
    // Reserve the parent batch before checking either threshold.
    // 判断两项额度是否充足前，先预留主代理整批工具的额度。
    serial(8, 12, {job("a"), job("extra")}, 1);
    serial(5, 12, {job("a"), job("b")});
    serial(8, 4, {job("a"), job("b"), barrier});
    serial(8, 12, {job("a"), invalid, job("b")});
    serial(8, 12, {job("a"), barrier, job("b"), job("extra")});
    check_delegation_policy();
    check_cancelled_usage();
    interrupt(Stop::Caller);
    interrupt(Stop::Failure);
    interrupt(Stop::ToolLimit);
}
