#include "agent/agent.h"
#include "agent/task_board.h"
#include "core/cancellation.h"
#include "core/plan.h"
#include "support/check.h"

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using mint::test::check;

void rejects(const std::function<void()>& fn, const char* message) {
    try {
        fn();
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::logic_error(message);
}

void test_plan_owners() {
    mint::TaskPlan plan;
    plan.update({{"step a", "in_progress", "worker-1"}, {"step b", "pending", "worker-2"}}, "");
    check(plan.render().find("[owner=worker-1]") != std::string::npos, "Missing owner in rendered plan");
    rejects([&] {
        plan.update({{"step a", "in_progress", "dup"}, {"step b", "pending", "dup"}}, "");
    }, "Duplicate active owner was accepted");
    // Reusing an owner after completion is valid.
    // 步骤完成后允许复用该负责人标识。
    plan.update({{"step a", "completed", "worker-1"}, {"step b", "in_progress", "worker-1"}}, "");
    check(plan.steps()[1].owner == "worker-1", "Owner reassignment failed");
    rejects([&] {
        plan.update({{"step a", "pending", "bad owner"}}, "");
    }, "Invalid owner string was accepted");
}

void test_task_board_primitives() {
    mint::TaskBoard board;
    board.claim(1, "subagent-1", "first task");
    rejects([&] { board.claim(1, "other", "dup id"); }, "Duplicate task ID accepted");
    rejects([&] { board.claim(2, "subagent-1", "dup owner"); }, "Duplicate active owner accepted");
    check(board.cancel_task(1) && board.is_cancelled(1), "Cancel failed");
    check(board.finish(1, mint::TaskState::Cancelled, 1, 2), "First finish should charge");
    check(!board.finish(1, mint::TaskState::Completed, 9, 9), "Second finish must not double-charge");
    const auto snap = board.snapshot();
    check(snap.size() == 1 && snap[0].state == mint::TaskState::Cancelled &&
           snap[0].requests == 1 && snap[0].calls == 2, "Snapshot did not preserve first finish");
    // Completed/cancelled owner can be claimed by a later task.
    // 已结束任务的负责人标识可被后续任务重新认领。
    board.claim(2, "subagent-1", "second task");
}

void cancel_before_launch() {
    using namespace mint;
    auto board = std::make_shared<TaskBoard>();
    bool stop = false;
    Agent agent({}, [](const Turn& turn) {
        if (turn.subagent) throw std::logic_error("Launched a cancelled task");
        return ModelReply{{}, {{"a", "delegate_task", {{"task", "first"}}},
                               {"b", "delegate_task", {{"task", "second"}}}}, {}};
    }, {.subagent_started = [&](std::size_t) { stop = true; }},
       {.delegation = true, .parallel_subagents = true});
    Session session;
    try {
        agent.ask(session, "coordinate", {.cancelled = [&] { return stop; }, .task_board = board});
        throw std::logic_error("Expected cancellation before launch");
    } catch (const Cancelled&) {}
    const auto tasks = board->snapshot();
    check(tasks.size() == 2, "Both slots should be claimed before startup callbacks");
    for (const auto& task : tasks) {
        check(task.state == TaskState::Cancelled && !task.requests && !task.calls && !board->cancel_task(task.id),
               "Unstarted task remained active after cancellation");
    }
}

} // namespace（匿名命名空间）

int main() {
    cancel_before_launch();
    test_plan_owners();
    test_task_board_primitives();
}
