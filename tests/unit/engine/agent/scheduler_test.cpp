#include "agent/agent.h"
#include "support/check.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using namespace mint;
using namespace std::chrono_literals;

using mint::test::check;

ToolCall read(std::string label, std::int64_t phase) {
    return {label, "read", {{"label", label}, {"phase", phase}}};
}

void schedule(std::size_t width) {
    const auto caller = std::this_thread::get_id();
    auto on_caller = [&] {
        check(std::this_thread::get_id() == caller, "Callback or exclusive handler left the caller thread");
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::int64_t phase = 0;
    std::atomic<std::size_t> active{0};
    std::size_t peak = 0;
    bool first_started = false, second_finished = false;
    std::vector<std::string> completed;
    ToolRegistry tools;
    tools.add({.name = "read", .description = "Read one label",
               .parameters = {{"label", ParameterType::String, "Label"},
                              {"phase", ParameterType::Integer, "Expected phase"}},
               .reusable = true, .parallel = true},
              [&](const ToolArguments& args) {
        const auto& label = std::get<std::string>(args.at("label"));
        const auto concurrent = ++active;
        std::unique_lock lock(mutex);
        check(phase == std::get<std::int64_t>(args.at("phase")), "Read crossed an exclusive call");
        peak = std::max(peak, concurrent);
        // Force b to finish before a without comparing run times. Bound waits on a broken scheduler.
        // 强制 b 先于 a 完成，不比较运行时间。即使调度出错也限制等待时长。
        if (width > 1 && label == "a") {
            first_started = true;
            changed.notify_all();
            check(changed.wait_for(lock, 5s, [&] { return second_finished; }), "Reads did not overlap");
        } else if (width > 1 && label == "b") {
            check(changed.wait_for(lock, 5s, [&] { return first_started; }), "First read did not start");
            second_finished = true;
            changed.notify_all();
        }
        completed.push_back(label);
        --active;
        return label;
    });

    auto barrier = [&](std::size_t expected) {
        on_caller();
        std::lock_guard lock(mutex);
        check(active == 0 && completed.size() == expected, "Exclusive call overtook a read");
        ++phase;
    };
    tools.add({"serial", "Ordinary read", {}, true}, [&](const auto&) {
        barrier(6);
        return "serial";
    });
    tools.add_write({"edit", "Edit", {}}, [&](const auto&, const auto&) {
        barrier(8);
        return "edit";
    });
    tools.add_command({"command", "Command", {}}, [&](const auto&, const auto&) {
        barrier(10);
        return "command";
    });

    const auto make_steps = [](std::initializer_list<std::pair<const char*, const char*>> items) {
        ToolArray array;
        for (const auto& [step, status] : items)
            array.items.emplace_back(ToolBox<ToolObject>(ToolObject{{{"step", std::string(step)}, {"status", std::string(status)}}}));
        return ToolBox<ToolArray>(std::move(array));
    };
    const auto first = make_steps({{"Load", "in_progress"}, {"Check", "pending"}});
    const auto second = make_steps({{"Load", "completed"}, {"Check", "in_progress"}});
    const std::vector<ToolCall> calls{
        {"start", "update_plan", {{"steps", first}}},
        read("a", 1), read("b", 1), read("c", 1), read("d", 1),
        {"advance", "update_plan", {{"steps", second}}},
        read("e", 2), read("f", 2), {"serial", "serial", {}},
        read("g", 3), read("h", 3), {"edit", "edit", {}},
        read("i", 4), read("j", 4), {"command", "command", {}},
        read("k", 5), read("l", 5)
    };
    std::vector<std::string> started, finished;
    AgentEvents events;
    events.tool_started = [&](auto, const ToolCall& call) {
        on_caller();
        started.push_back(call.id);
    };
    events.tool_finished = [&](auto, const ToolCall& call, const ToolResult& result) {
        on_caller();
        check(call.id == result.call_id && !result.failed && !result.reused, "Wrong completion event");
        finished.push_back(call.id);
    };
    events.plan_updated = [&](const TaskPlan& plan) {
        barrier(plan.steps().front().status == "completed" ? 4 : 0);
    };
    AgentConfig config;
    config.max_calls = calls.size();
    config.max_parallel_reads = width;
    config.planning = true;
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        on_caller();
        if (turn.steps.empty()) return {"", calls, {}};
        check(turn.answer_only && turn.steps.size() == 1, "Unexpected request or call budget");
        const auto& results = turn.steps.front().results;
        check(results.size() == calls.size() && started.size() == calls.size() &&
              finished.size() == calls.size(), "Missing tool result or event");
        for (std::size_t i = 0; i < calls.size(); ++i) {
            const auto& call = calls[i];
            check(started[i] == call.id && finished[i] == call.id && results[i].call_id == call.id,
                  "Events or model results out of order");
            if (call.name != "update_plan") check(results[i].output == call.id, "Output misattributed");
        }
        return {"done", {}, {}};
    }, events, config);
    Session session;
    check(agent.ask(session, "schedule") == "done", "No answer");
    check(peak == width && completed.size() == 12 && phase == 5, "Incorrect concurrency or barrier count");
    const bool reversed = std::ranges::find(completed, "b") < std::ranges::find(completed, "a");
    check(reversed == (width > 1), "Unexpected handler completion order");
    const auto& tasks = session.plan().steps();
    check(tasks.size() == 2 && tasks[0].ok == 4 && tasks[1].ok == 11, "Incorrect plan attribution");
}

void cache_order() {
    ToolRegistry tools;
    std::atomic<int> first_runs{}, other_runs{};
    tools.add({.name = "page", .description = "Load a page",
               .parameters = {{"n", ParameterType::Integer, "Number", std::int64_t{1}}},
               .reusable = true, .parallel = true}, [&](const ToolArguments& args) {
        if (std::get<std::int64_t>(args.at("n")) == 1) {
            if (++first_runs == 1) throw std::runtime_error("temporary failure");
            return "retried";
        }
        ++other_runs;
        return "other";
    });
    // A failed read cannot supply a reuse hint. The first successful retry owns the reference.
    // 读取失败时不能返回复用提示。后续引用必须指向首次成功的重试。
    const std::vector<ToolCall> calls{
        {"one", "page", {}}, {"invalid", "page", {{"n", true}}},
        {"two", "page", {{"n", std::int64_t{2}}}}, {"retry", "page", {{"n", nullptr}}},
        {"same", "page", {{"n", std::int64_t{1}}}}, {"same2", "page", {{"n", std::int64_t{2}}}}
    };
    int groups = 0;
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        if (turn.steps.empty()) return {"", calls, {}};
        const auto& results = turn.steps.front().results;
        check(results.size() == calls.size(), "Incomplete read group");
        check(results[0].failed && results[1].failed && results[2].output == "other", "Lost error or success");
        check(results[3].output == "retried" && results[4].reused_from == "retry" &&
              results[5].reused_from == "two", "Incorrect cache reference");
        return {"ok", {}, {}};
    }, {.parallel_started = [&](auto, auto workers) {
        check(workers == 2, "Started a worker for a duplicate or invalid call");
        ++groups;
    }}, {.max_parallel_reads = 8});
    Session session;
    agent.ask(session, "retry");
    check(first_runs == 2 && other_runs == 1 && groups == 1, "Incorrect read or retry count");
}
} // namespace（匿名命名空间）

int main() {
    schedule(2);
    schedule(1);
    cache_order();
}
