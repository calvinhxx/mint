#include "runtime/agent_runtime.h"
#include "runtime/event.h"
#include "support/check.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {
using namespace mint;
using mint::test::check;

struct Script final : Provider {
    Script() : Provider({"test", "local", {1000, 100, 2000}}) {}
    std::string_view protocol() const override { return "local"; }
    void preflight() const override {}
    ContextReport take_context() override { return {}; }
    ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t) override {
        budget.reserve(100);
        if (turn.messages.back().content == "fail") throw std::runtime_error("offline");
        budget.settle({100, 40, 10}, true);
        if (!turn.steps.empty()) return {"done", {}, {}};
        const ToolBox<ToolArray> steps(ToolArray{{ToolBox<ToolObject>(ToolObject{{{"step", "Inspect"}, {"status", "in_progress"}}})}});
        return {"", {
            {"p", "update_plan", {{"steps", steps}}},
            {"a", "read", {{"path", "a"}}}, {"repeat", "read", {{"path", "a"}}},
            {"b", "read", {{"path", "b"}}}, {"x", "private-model-text", {}}
        }, {}};
    }
};

struct ConflictingStore final : SessionRepository {
    ConversationState open(const std::string& name, bool) const override { return {Session{}, name, 1}; }
    void check_current(const ConversationState& state) const override {
        if (state.name == "stale") throw std::runtime_error("stale");
    }
    void save(ConversationState&, std::string) const override { throw std::runtime_error("conflict"); }
};

struct Trace {
    std::vector<RuntimeEvent> events;
    std::thread::id caller = std::this_thread::get_id();
    std::atomic<bool> wrong_thread = false;

    template<class T>
    std::vector<T> collect() const {
        std::vector<T> values;
        for (const auto& event : events)
            if (const auto* value = std::get_if<T>(&event.data)) values.push_back(*value);
        return values;
    }

    void verify(const AgentRuntime& runtime, std::uint64_t turn, TurnStatus status) const {
        check(!wrong_thread && collect<TurnStarted>().size() == 1 && collect<TurnFinished>().size() == 1,
              "Invalid delivery thread or turn boundaries");
        for (std::size_t i = 0; i < events.size(); ++i) {
            const auto& event = events[i];
            check(event.turn_id == turn && event.sequence == i + 1 && !event.subagent_id,
                  "Invalid event sequence or attribution");
        }
        check(std::get<TurnStarted>(events.front().data).max_steps == 2, "Missing turn limits");
        const auto& end = std::get<TurnFinished>(events.back().data);
        check(end.status == status && runtime.last_usage() && end.budget == runtime.last_usage()->budget.snapshot(),
              "Terminal status or usage mismatch");
    }
};

void check_work(const Trace& trace) {
    check(std::holds_alternative<InferenceStarted>(trace.events.at(1).data) &&
          std::holds_alternative<InferenceFinished>(trace.events.at(2).data) &&
          std::holds_alternative<BudgetUpdated>(trace.events.at(3).data) &&
          std::holds_alternative<ToolStarted>(trace.events.at(4).data), "Inference events out of order");
    const auto starts = trace.collect<InferenceStarted>();
    const auto replies = trace.collect<InferenceFinished>();
    check(starts.size() == 2 && !starts[0].answer_only && starts[1].answer_only && starts[1].step == 2,
          "Missing answer-only inference");
    check(replies.size() == 2 && replies[0].tool_calls == 5 && replies[1].tool_calls == 0,
          "Incorrect inference results");
    const auto updates = trace.collect<BudgetUpdated>();
    check(updates.size() == 2 && updates[0].budget.requests == 1 &&
          updates[1].budget == BudgetSnapshot{2, 0, 200, 80, 20, 168000, true, false},
          "Expected one cumulative budget update per inference");
    const auto plans = trace.collect<PlanUpdated>();
    check(plans.size() == 1 && plans[0].active_step == 1 && plans[0].steps == 1, "Plan event lost");
    const auto reads = trace.collect<ParallelReadsStarted>();
    check(reads.size() == 1 && reads[0].workers == 2, "Duplicate read scheduled");
    const auto tools = trace.collect<ToolStarted>();
    const auto results = trace.collect<ToolFinished>();
    check(tools.size() == 5 && results.size() == 5 && tools[4].name == "unknown", "Unexpected tool metadata");
    for (std::size_t i = 0; i < tools.size(); ++i) {
        const auto status = i == 4 ? ExecutionStatus::Failed : ExecutionStatus::Succeeded;
        check(tools[i].index == i + 1 && results[i].index == tools[i].index &&
              results[i].status == status && results[i].reused == (i == 2), "Tool event mismatch");
        check(results[i].duration.has_value() == (i != 2 && i != 4), "Unexpected tool handler timing");
    }
}
} // namespace（匿名命名空间）

int main() {
    using namespace mint;
    ToolRegistry tools;
    tools.add({.name = "read", .description = "Read", .parameters = {{"path", ParameterType::String, "Path"}},
               .reusable = true, .parallel = true}, [](const auto&) { return "private-result"; });
    AgentRuntime runtime(std::move(tools), ModelRouter(std::make_unique<Script>(), nullptr, {}, 8192),
                         {.max_steps = 2, .planning = true}, std::make_unique<ConflictingStore>());
    Trace trace;
    // A failing listener cannot suppress another listener or the per-call callbacks.
    // 一个监听器抛出异常时，其他监听器和本次调用的回调仍应收到通知。
    auto broken = runtime.subscribe([](const RuntimeEvent&) { throw std::runtime_error("observer"); });
    auto recording = runtime.subscribe([&](const RuntimeEvent& event) {
        if (std::this_thread::get_id() != trace.caller) trace.wrong_thread = true;
        else trace.events.push_back(event);
    });
    std::size_t legacy = 0;
    auto result = runtime.ask("inspect", {}, {.tool_finished = [&](auto, const auto&, const auto&) { ++legacy; }});
    check(result.answered() && result.observer_errors == trace.events.size() && legacy == 5, "Observer interference");
    trace.verify(runtime, 1, TurnStatus::Completed);
    check_work(trace);
    broken.reset();

    trace.events.clear();
    result = runtime.ask("fail");
    trace.verify(runtime, 2, TurnStatus::Failed);
    check(!result.observer_errors && trace.collect<InferenceFinished>().at(0).status == ExecutionStatus::Failed &&
          trace.collect<BudgetUpdated>().at(0).budget.unconfirmed == 1, "Failed request lost its reservation");

    trace.events.clear();
    bool stop = false;
    runtime.ask("stop", {.cancelled = [&] { return stop; }}, {.plan_updated = [&](const TaskPlan&) { stop = true; }});
    trace.verify(runtime, 3, TurnStatus::Cancelled);
    check(trace.collect<ToolStarted>().size() == 1, "Executed more tools after cancellation");

    trace.events.clear();
    runtime.clear();
    runtime.open("stale");
    runtime.ask("stale");
    trace.verify(runtime, 4, TurnStatus::Failed);
    check(trace.events.size() == 2 && runtime.last_usage()->budget.snapshot().requests == 0,
          "Stale session published model activity");

    trace.events.clear();
    runtime.open("race");
    result = runtime.ask("inspect");
    trace.verify(runtime, 5, TurnStatus::SaveFailed);
    check(result.answered() && result.answer == "done", "Save conflict hid the completed answer");
}
