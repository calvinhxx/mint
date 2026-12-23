#include "agent/agent.h"
#include "core/cancellation.h"
#include "core/text.h"
#include "support/check.h"

#include <chrono>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mint;
using mint::test::check;

struct Backend final : AgentBackend {
    bool parallel = false;
    std::function<void()> before;
    std::function<AgentReport(const AgentTask&)> answer;

    void preflight() const override { if (before) before(); }
    bool supports_parallel() const noexcept override { return parallel; }
    AgentReport run(const AgentTask& task) const override { return answer(task); }
};

ToolCall job(std::string id, std::string task) {
    return {std::move(id), "delegate_task", {{"task", std::move(task)}}};
}

void verification_room() {
    auto backend = std::make_shared<Backend>();
    int launches = 0, checks = 0, writes = 0;
    backend->answer = [&](const AgentTask& task) -> AgentReport {
        ++launches;
        check(task.max_steps == 2 && task.max_calls == 1);
        return {"report", 2, 1};
    };
    ToolRegistry tools;
    tools.add_command({"check", "Verify", {}}, [&](const auto&, const auto&) {
        if (++checks == 1) throw CommandFailed(1, "test failure");
        return "ok";
    });
    tools.add_write({"write", "Edit", {}}, [&](const auto&, const auto&) { ++writes; return "ok"; });
    AgentConfig config{.max_steps = 8, .max_calls = 5, .delegation = true,
                       .verification = ToolCall{"", "check", {}}};
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        if (turn.steps.empty()) return {"", {job("inspect", "investigate")}, {}};
        const auto& previous = turn.steps.back();
        if (turn.steps.size() == 1) {
            check(!previous.results.front().failed);
            check(previous.notice.find("repair") != std::string::npos);
            return {"draft", {}, {}};
        }
        if (turn.steps.size() == 2) {
            check(previous.feedback.find("test failure") != std::string::npos);
            return {"", {{"fix", "write", {}}}, {}};
        }
        check(turn.answer_only && previous.notice.find("Final text") != std::string::npos);
        return {"verified", {}, {}};
    }, {}, config, {backend});
    Session session;
    check(agent.ask(session, "fix", {.request_estimate = [&] { return launches ? 3 : 5; }}) == "verified");
    check(launches == 1 && checks == 2 && writes == 1);

    // A tighter forecast prevents launch. It does not grant or charge an extra request.
    // 预测额度缩小时阻止委派，不会额外授予或消耗请求。
    Agent tight(tools, [&](const Turn& turn) -> ModelReply {
        if (turn.steps.empty()) return {"", {job("inspect", "investigate")}, {}};
        check(turn.steps.size() == 1 && turn.steps.front().results.front().failed);
        return {"local", {}, {}};
    }, {}, config, {backend});
    check(tight.ask(session, "inspect", {.request_estimate = [] { return 4; }}) == "local");
    check(launches == 1 && checks == 3);
}

void serial() {
    auto backend = std::make_shared<Backend>();
    int checks = 0;
    std::size_t launches = 0;
    backend->before = [&] { ++checks; };
    backend->answer = [&](const AgentTask& task) -> AgentReport {
        check(!task.parallel && task.id == ++launches && task.max_parallel_reads == 3);
        check(task.max_steps == 4 - task.id && task.max_calls == 3 - task.id);
        if (task.id == 1) {
            check(task.task == "inspect one");
            return {std::string(4067, 'a') + "🌱" + std::string(100, 'b'), 2, 1};
        }
        check(task.task == "inspect two");
        return {"second report", 2, 1};
    };
    // Charge even invalid calls, but only valid launches consume backend slots.
    // 失败的调用也计入工具次数，只有实际启动的任务才占用后端槽位。
    const AgentConfig config{.max_steps = 6, .max_calls = 7, .max_parallel_reads = 3, .delegation = true};
    Agent agent({}, [&](const Turn& turn) -> ModelReply {
        check(checks == 1 && !turn.subagent);
        if (turn.steps.empty())
            return {"", {job("empty", "  "), job("large", std::string(2049, 'x')), job("a", "inspect one"),
                         job("b", "inspect two"), job("extra", "third")}, {}};
        const auto& results = turn.steps.front().results;
        check(turn.answer_only && results.size() == 5 && results[0].failed && results[1].failed && results[4].failed);
        const auto& first = results[2].output;
        check(!results[2].failed && is_text(first) && first.size() <= 4096);
        check(first == std::string(4067, 'a') + "\n[subagent report truncated]");
        check(!results[3].failed && results[3].output == "second report");
        return {"done", {}, {}};
    }, {}, config, {backend});
    Session session;
    check(agent.ask(session, "inspect") == "done" && launches == 2);
    try {
        Agent invalid({}, {}, {}, config, AgentBackends{nullptr, backend});
        throw std::logic_error("Accepted a second backend without parallel delegation");
    } catch (const std::invalid_argument&) {}
}

void pair(bool left, bool right) {
    const bool parallel = left && right;
    const auto caller = std::this_thread::get_id();
    std::promise<void> started, finished;
    auto first_started = started.get_future();
    auto second_finished = finished.get_future();
    const auto slot = [&](std::size_t id, bool enabled) {
        auto backend = std::make_shared<Backend>();
        backend->parallel = enabled;
        backend->answer = [&, id](const AgentTask& task) -> AgentReport {
            check(task.id == id && task.parallel == parallel && task.task == std::to_string(id));
            if (parallel) {
                check(task.max_steps == 4 - id && task.max_calls == 4 - id && task.max_parallel_reads == 4 - id);
                // Finish the second investigation first. Publication must remain in launch order.
                // 第二个任务先完成，发布结果时仍须保持启动顺序。
                if (id == 1) {
                    started.set_value();
                    check(second_finished.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
                } else {
                    check(first_started.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
                    finished.set_value();
                }
            } else {
                check(std::this_thread::get_id() == caller);
            }
            return {"report " + std::to_string(id), 1, 0};
        };
        return backend;
    };
    std::vector<std::size_t> ids;
    Agent agent({}, [](const Turn& turn) -> ModelReply {
        check(!turn.subagent);
        if (turn.steps.empty()) return {"", {job("z", "1"), job("a", "2")}, {}};
        const auto& results = turn.steps.front().results;
        check(results.size() == 2 && results[0].call_id == "z" && results[0].output == "report 1");
        check(results[1].call_id == "a" && results[1].output == "report 2");
        return {"done", {}, {}};
    }, {.subagent_finished = [&](auto id, auto requests, auto calls) {
        check(std::this_thread::get_id() == caller && requests == 1 && calls == 0);
        ids.push_back(id);
    }}, {.max_steps = 7, .max_calls = 7, .max_parallel_reads = 5, .delegation = true, .parallel_subagents = true},
       {slot(1, left), slot(2, right)});
    Session session;
    check(agent.ask(session, "pair") == "done" && ids == std::vector<std::size_t>{1, 2});
}

void failures() {
    auto backend = std::make_shared<Backend>();
    int requests = 0, published = 0;
    Agent agent({}, [&](const Turn& turn) -> ModelReply {
        check(!turn.subagent && ++requests == 1);
        return {"", {job("job", "private task")}, {}};
    }, {.tool_finished = [&](auto, const auto&, const auto&) { ++published; }}, {.delegation = true}, {backend});
    Session session;
    session.remember("previous", "kept");
    bool stopped = false;
    auto reject = [&](int expected, bool cancel = false) {
        requests = 0;
        try {
            agent.ask(session, "inspect", {.cancelled = [&] { return stopped; }});
            throw std::logic_error("Invalid backend result was accepted");
        } catch (const Cancelled&) {
            check(cancel);
        } catch (const std::runtime_error&) {
            check(!cancel);
        }
        check(requests == expected && !published && session.history().size() == 2);
    };
    backend->before = [] { throw std::runtime_error("Unavailable"); };
    reject(0);
    backend->before = {};
    const auto huge = std::numeric_limits<std::size_t>::max();
    for (const AgentReport& report : std::vector<AgentReport>{
             {"", 1, 0}, {" \t", 1, 0}, {"bad", 0, 0}, {"bad", 4, 0}, {"bad", 1, 7},
             {"bad", huge, 0}, {"bad", 1, huge}}) {
        backend->answer = [report](const auto&) { return report; };
        reject(1);
    }
    backend->answer = [](const auto&) -> AgentReport { throw std::runtime_error("Offline"); };
    reject(1);
    backend->answer = [&](const AgentTask& task) -> AgentReport {
        stopped = true;
        check(task.cancelled && task.cancelled());
        return {"late answer", 1, 0};
    };
    reject(1, true);
}

void cancel_sibling() {
    auto backend = std::make_shared<Backend>();
    backend->parallel = true;
    std::promise<void> ready;
    auto waiting = ready.get_future();
    bool observed_stop = false;
    backend->answer = [&](const AgentTask& task) -> AgentReport {
        // A report that exceeds its share must cancel a running peer before the group joins.
        // 超出分配额度的报告必须在等待整组退出之前取消同组任务。
        if (task.id == 1) {
            check(waiting.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
            return {"too many calls", 1, task.max_calls + 1};
        }
        ready.set_value();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!task.cancelled() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        observed_stop = task.cancelled();
        return {"late report", 1, 0};
    };
    int requests = 0;
    Agent agent({}, [&](const Turn&) -> ModelReply {
        ++requests;
        return {"", {job("a", "first"), job("b", "second")}, {}};
    }, {}, {.delegation = true, .parallel_subagents = true}, {backend, backend});
    Session session;
    try {
        agent.ask(session, "inspect");
        throw std::logic_error("Expected excessive backend usage to stop the turn");
    } catch (const std::runtime_error&) {}
    check(observed_stop && requests == 1 && session.history().empty());
}
} // namespace（匿名命名空间）

int main() {
    verification_room();
    serial();
    pair(true, true);
    pair(false, true);
    pair(true, false);
    failures();
    cancel_sibling();
}
