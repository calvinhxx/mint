#include "core/cancellation.h"
#include "runtime/agent_runtime.h"
#include "support/check.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace {
using mint::test::check;

class ControlledBackend final : public mint::AgentBackend {
public:
    ControlledBackend(std::function<mint::AgentReport(const mint::AgentTask&)> run_fn)
        : run_fn_(std::move(run_fn)) {}
    bool supports_parallel() const noexcept override { return true; }
    mint::AgentReport run(const mint::AgentTask& task) const override { return run_fn_(task); }

private:
    std::function<mint::AgentReport(const mint::AgentTask&)> run_fn_;
};

class TestProvider final : public mint::Provider {
public:
    explicit TestProvider(mint::Model model)
        : mint::Provider({"test", "local", {}, {}, {}}), model_(std::move(model)) {}
    std::string_view protocol() const override { return "local"; }
    void preflight() const override {}
    mint::ContextReport take_context() override { return {}; }
    mint::ModelReply infer(const mint::Turn& turn, mint::TurnBudget& budget, std::size_t) override {
        budget.reserve(10);
        budget.settle({10, 0, 5}, true);
        return model_(turn);
    }

private:
    mint::Model model_;
};

void cancel_before_first_reservation(std::size_t target) {
    using namespace mint;
    auto provider = [target] {
        return std::make_unique<TestProvider>([target](const Turn& turn) {
            if (turn.subagent) return ModelReply{"survived", {}, {}};
            if (turn.steps.empty())
                return ModelReply{{}, {{"a", "delegate_task", {{"task", "one"}}},
                                       {"b", "delegate_task", {{"task", "two"}}}}, {}};
            const auto& results = turn.steps.front().results;
            check(results.at(target - 1).failed && results.at(2 - target).output == "survived",
                   "Cancellation lost the surviving report");
            return ModelReply{"done", {}, {}};
        });
    };
    AgentRuntime runtime({}, {provider(), provider(), {}, 8192, provider()},
                         {.delegation = true, .parallel_subagents = true});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    const auto result = runtime.ask("pair", {.cancelled = [&] { return std::chrono::steady_clock::now() >= deadline; }},
                                    {.subagent_started = [&](std::size_t id) {
        if (id == target) check(runtime.cancel_task(id), "Missing task at launch");
    }});
    check(result.status == TurnStatus::Completed && result.answer == "done",
           "Surviving native task waited for a cancelled reservation");
    const auto& budget = runtime.run_usage().budget;
    check(budget.requests == 3 && !budget.unconfirmed, "Unexpected charge for a cancelled task");
}

void test_single_task_cancellation_in_runtime() {
    std::mutex mutex;
    std::condition_variable cv;
    bool both_started = false;
    int started = 0;

    auto wait_both = [&] {
        std::unique_lock lock(mutex);
        if (++started == 2) {
            both_started = true;
            cv.notify_all();
        } else {
            cv.wait_for(lock, std::chrono::seconds(5), [&] { return both_started; });
        }
    };

    mint::AgentBackends backends;
    backends[0] = std::make_shared<ControlledBackend>([&](const mint::AgentTask& task) {
        wait_both();
        for (int i = 0; i < 100; ++i) {
            mint::check_cancelled(task.cancelled);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return mint::AgentReport{"task1-unexpected", 1, 0};
    });
    backends[1] = std::make_shared<ControlledBackend>([&](const mint::AgentTask& task) {
        wait_both();
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        mint::check_cancelled(task.cancelled);
        return mint::AgentReport{"task2-ok", 1, 0};
    });

    int model_calls = 0;
    std::string replayed_first;
    std::string replayed_second;
    std::atomic<bool> polled_worker{};
    mint::Model model = [&](const mint::Turn& turn) {
        if (++model_calls == 1) {
            return mint::ModelReply{
                {},
                {{"c1", "delegate_task", {{"task", "left"}}},
                 {"c2", "delegate_task", {{"task", "right"}}}},
                {},
            };
        }
        replayed_first = turn.steps.front().results.at(0).output;
        replayed_second = turn.steps.front().results.at(1).output;
        return mint::ModelReply{"done", {}, {}};
    };

    // Exercise AgentRuntime live inspection and targeted cancel_task(1).
    // 验证运行时并发期间可查看归属并精准取消单个任务。
    auto primary = std::make_unique<TestProvider>(model);
    mint::ModelRouter router(std::move(primary), nullptr, {}, 8192);
    mint::AgentConfig config;
    config.delegation = true;
    config.parallel_subagents = true;
    config.max_steps = 8;
    config.max_calls = 8;
    config.max_parallel_reads = 2;
    mint::AgentRuntime runtime({}, std::move(router), config, {}, std::move(backends));

    mint::TurnResult result;
    std::thread runner([&] {
        const auto owner = std::this_thread::get_id();
        result = runtime.ask("coordinate", {.cancelled = [&] {
            if (std::this_thread::get_id() != owner) polled_worker = true;
            return false;
        }});
    });

    // Wait for both backends to start before requesting cancellation from the host thread.
    // 等待两个后端都已启动，再从宿主线程请求取消。
    {
        std::unique_lock lock(mutex);
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return both_started; });
    }
    const auto live = runtime.active_tasks();
    const bool cancelled_one = runtime.cancel_task(1);
    runner.join();

    check(live.size() == 2 && live[0].owner == "subagent-1" && live[1].owner == "subagent-2",
           "Unexpected task ownership labels");
    check(!polled_worker, "A worker polled the host cancellation callback");
    check(cancelled_one, "Failed to cancel task 1 while running");
    check(result.status == mint::TurnStatus::Completed && result.answer == "done",
           "Healthy sibling should allow parent turn to complete");
    check(result.external == mint::ExternalUsage{2, 1, 1, 0},
           "A targeted cancellation must not count as a completed external report");
    check(replayed_first.find("cancelled") != std::string::npos, "Task 1 should report cancellation");
    check(replayed_second == "task2-ok", "Task 2 should still complete");

    const auto final_tasks = runtime.active_tasks();
    check(final_tasks.size() == 2, "Expected two recorded tasks");
    check(final_tasks[0].state == mint::TaskState::Cancelled && final_tasks[0].charged,
           "Task 1 final state wrong");
    check(final_tasks[1].state == mint::TaskState::Completed && final_tasks[1].charged &&
           final_tasks[1].requests == 1, "Task 2 final state wrong");
}

} // namespace（匿名命名空间）

int main() {
    cancel_before_first_reservation(1);
    cancel_before_first_reservation(2);
    test_single_task_cancellation_in_runtime();
}
