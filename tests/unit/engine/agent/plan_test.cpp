#include "agent/agent.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <stdexcept>

namespace {
using namespace mint;
using mint::test::check;

void invalid(auto operation) {
    try {
        operation();
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::logic_error("Invalid plan accepted");
}

void lifecycle() {
    TaskPlan plan;
    check(plan.empty() && !plan.complete());
    plan.update({{"Read", "in_progress"}, {"Build", "pending"}}, "");
    plan.record(false, false);
    plan.record(false, true);
    plan.record(true, false);
    plan.update({{"Build", "blocked"}, {"Read", "completed"}}, "Missing SDK");
    plan.record(false, false);
    const auto& read = plan.steps().at(1);
    check(read.ok == 1 && read.failed == 1 && read.reused == 1);
    check(plan.steps().at(0).ok == 0 && !plan.complete() && plan.explanation() == "Missing SDK");
    const auto before = plan.render();
    for (const std::string label : {"", " ", " extra", "extra ", "x\nline", "x\t", "\x1b[2J", "\xe2\x80\xae", "\xff"})
        invalid([&] { plan.update({{label, "pending"}}, ""); });
    invalid([&] { plan.update({{std::string(161, 'x'), "pending"}}, ""); });
    invalid([&] { plan.update({{"Build", "blocked"}}, std::string(321, 'x')); });
    invalid([&] { plan.update({{"Read", "completed"}, {"Read", "pending"}}, ""); });
    invalid([&] { plan.update({{"Read", "in_progress"}, {"Build", "in_progress"}}, ""); });
    invalid([&] { plan.update({{"Build", "blocked"}}, ""); });
    invalid([&] { plan.update({}, ""); });
    check(plan.render() == before);
    plan.update({{"Build", "completed"}, {"Inspect", "completed"}}, "");
    check(plan.complete() && plan.steps()[1].ok == 0);
    plan.update({{"Build", "in_progress"}, {"Inspect", "completed"}}, "");
    check(!plan.complete());
}

void tracking() {
    Session first, other;
    TaskPlan original;
    original.update({{"Original", "blocked"}}, "Awaiting input");
    first.set_plan(original);
    ToolRegistry tools;
    tools.add({"inspect", "Inspect", {}, true}, [](const auto&) { return "ok"; });
    const ToolCall inspect{"inspect", "inspect", {}};
    const ToolBox<ToolArray> steps(ToolArray{{ToolBox<ToolObject>(ToolObject{{{"step", "Verify"}, {"status", "in_progress"}}})}});
    const ToolCall update{"plan", "update_plan", {{"steps", steps}}};
    int events = 0;
    Agent agent(tools, [&](const Turn& turn) -> ModelReply {
        const auto& question = turn.messages.back().content;
        if (question == "isolated") {
            check(turn.messages.size() == 1 && turn.previous_plan.empty());
            check(turn.project_instructions == "project convention");
            return {"answer", {}, {}};
        }
        if (question == "other") {
            check(turn.previous_plan.empty());
            return {"answer", {}, {}};
        }
        check(turn.previous_plan.find("Awaiting input") != std::string::npos);
        if (!turn.steps.empty()) return {"answer", {}, {}};
        if (question == "unrelated") return {"", {inspect}, {}};
        return {"", {update, inspect}, {}};
    }, {.plan_updated = [&](const TaskPlan& plan) {
        check(plan.steps()[0].step == "Verify" && plan.steps()[0].ok == 0);
        ++events;
    }}, {.planning = true});

    // A cancelled proposal is visible live but cannot replace the last committed plan.
    // 取消前可以看到实时计划，但取消后不能覆盖上次提交的计划。
    try {
        agent.ask(first, "cancel", {.cancelled = [&] { return events > 0; }});
        throw std::logic_error("Expected cancellation");
    } catch (const Cancelled&) {}
    check(events == 1 && first.history().empty() && first.plan().render() == original.render());
    agent.ask(first, "unrelated");
    check(first.plan().render() == original.render());
    agent.ask(first, "isolated", {.project_instructions = "project convention", .history_limit = 0});
    check(first.history().size() == 4 && first.plan().render() == original.render());
    agent.ask(first, "continue");
    check(first.plan().steps()[0].ok == 1 && events == 2);
    agent.ask(other, "other");
    check(other.plan().empty());
    first.clear();
    check(first.plan().empty() && first.history().empty());
}
} // namespace（匿名命名空间）

int main() {
    lifecycle();
    tracking();
}
