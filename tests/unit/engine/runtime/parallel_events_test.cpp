#include "runtime/agent_runtime.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace mint;
using mint::test::check;

struct Script {
    std::atomic<bool> second_done = false;
    bool fail = false;
};

// Exercise the actual router with distinct groups inside a single model reply.
// 用同一条模型回复中的多个委派组测试真实路由和预算分配。
struct GroupScript {
    std::size_t first_size;
    std::size_t second_size;
    std::uint64_t second_tokens;
    bool withdraw = false;
    std::atomic<bool> ready{false};
    std::array<std::uint64_t, 8> shares{};
    std::array<std::size_t, 8> prior_requests{};
};

class GroupProvider final : public Provider {
public:
    explicit GroupProvider(GroupScript& script) : Provider({"mock", "local", {0, 0, 0}}), script_(script) {}
    std::string_view protocol() const override { return "test"; }
    void preflight() const override {}
    ContextReport take_context() override { return {}; }
    std::unique_ptr<Provider> clone() const override { return std::make_unique<GroupProvider>(script_); }

    ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t) override {
        const auto id = turn.subagent_id;
        if (id) {
            script_.shares.at(id - 1) = budget.limits().input;
            script_.prior_requests.at(id - 1) = budget.snapshot().requests;
        }
        auto tokens = id > script_.first_size ? script_.second_tokens : std::uint64_t{80};
        if (script_.withdraw && id == 4) {
            script_.ready = true;
            tokens = 80;
        } else if (script_.withdraw && id == 5) {
            // Slot 0 withdrew. Slot 1 must still wait until slot 2 checks its own share.
            // 槽位 0 已取消。槽位 1 仍须等待槽位 2 检查自身份额。
            while (!script_.ready) {
                check_cancelled(turn.cancelled);
                std::this_thread::yield();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        budget.reserve(tokens);
        budget.settle({tokens, 0, 10}, true);
        if (id || !turn.steps.empty()) return {"done", {}, {}};
        std::vector<ToolCall> jobs;
        for (std::size_t i = 0; i < script_.first_size + script_.second_size; ++i) {
            if (i == script_.first_size) jobs.push_back({"read", "read_file", {}});
            jobs.push_back({"job" + std::to_string(i), "delegate_task", {{"task", std::to_string(i)}}});
        }
        return {"", std::move(jobs), {}};
    }

private:
    GroupScript& script_;
};

void adjacent_groups(std::size_t first, std::size_t second, bool over_budget = false, bool withdraw = false) {
    GroupScript script{first, second, over_budget ? 250u : 80u, withdraw};
    const auto provider = [&] { return std::make_unique<GroupProvider>(script); };
    ToolRegistry tools;
    tools.add({"read_file", "Read evidence", {}}, [](const auto&) { return "evidence"; });
    ModelRouter router(provider(), provider(), {.input = 880}, 8192, provider());
    AgentRuntime runtime(std::move(tools), std::move(router),
                         {.max_steps = 14, .delegation = true, .max_subagents = first + second,
                          .parallel_subagents = true});
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    const auto result = runtime.ask("inspect", {.cancelled = [&] { return std::chrono::steady_clock::now() >= end; }},
                                    {.subagent_started = [&](std::size_t id) {
        if (withdraw && id == 3) check(runtime.cancel_task(id));
    }});
    const auto& tally = runtime.run_usage().budget;
    check(!tally.unconfirmed && !tally.overrun, "A worker reused an earlier group's budget");
    if (over_budget) {
        check(result.status == TurnStatus::Failed && result.error.find("input budget") != std::string::npos);
        check(tally.input == (first + 1) * 80 && tally.requests == first + 1);
        return;
    }
    check(result.status == TurnStatus::Completed, "A stale worker slot stalled the next group");
    check(tally.requests == first + second + 2 && tally.input == tally.requests * 80);
    const auto left = 880 - (first + 1) * 80;
    for (std::size_t i = 0; i < second; ++i) {
        check(!script.prior_requests[first + i]);
        check(script.shares[first + i] == left / second + (i < left % second ? 1 : 0));
    }
}

class Investigator final : public Provider {
public:
    explicit Investigator(Script& script) : Provider({"model", "local", {}}), script_(script) {}
    std::string_view protocol() const override { return "test"; }
    void preflight() const override {}
    ContextReport take_context() override { return {}; }

    ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t) override {
        budget.reserve(80);
        if (turn.subagent && turn.on_retry) turn.on_retry({1, 2, 503, 100});
        if (turn.parallel_subagent && turn.subagent_id == 1) {
            // Force the second slot to settle first, even on the failure path.
            // 强制第二个槽位优先结算，失败路径也保持相同顺序。
            while (!script_.second_done.load()) std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            if (script_.fail) throw std::runtime_error("Child failed");
        }
        budget.settle({80, 10, 10}, true);
        if (turn.subagent) {
            if (turn.subagent_id == 2) script_.second_done = true;
            return {"private report", {}, {}};
        }
        if (!turn.steps.empty()) return {"done", {}, {}};
        return {"", {{"a", "delegate_task", {{"task", "first"}}},
                     {"b", "delegate_task", {{"task", "second"}}}}, {}};
    }

private:
    Script& script_;
};

void exercise(bool parallel) {
    Script script;
    const auto provider = [&] { return std::make_unique<Investigator>(script); };
    ModelRouter router(provider(), provider(), {}, 8192, parallel ? provider() : nullptr);
    AgentRuntime runtime({}, std::move(router), {.delegation = true, .parallel_subagents = parallel});
    const auto owner = std::this_thread::get_id();
    std::vector<RuntimeEvent> events;
    auto subscription = runtime.subscribe([&](const RuntimeEvent& event) {
        check(owner == std::this_thread::get_id());
        events.push_back(event);
    });
    for (bool fail : {false, true, false}) {
        if (fail && !parallel) continue;
        script.fail = fail;
        script.second_done = false;
        events.clear();
        std::vector<std::size_t> retries;
        const auto result = runtime.ask("delegate", {.on_retry = [&](InferenceRetry retry, std::size_t id, bool buffered) {
            check(std::this_thread::get_id() == owner && buffered == parallel && retry.status == 503);
            retries.push_back(id);
        }});
        check(retries == std::vector<std::size_t>{1, 2});
        check(!result.observer_errors && result.status == (fail ? TurnStatus::Failed : TurnStatus::Completed));
        std::vector<std::size_t> starts, replies, children, totals;
        std::size_t groups = 0, failed = 0;
        for (const auto& event : events) {
            const auto& data = event.data;
            if (std::holds_alternative<ParallelSubagentsStarted>(data)) ++groups;
            if (std::holds_alternative<InferenceStarted>(data)) starts.push_back(event.subagent_id);
            if (const auto* reply = std::get_if<InferenceFinished>(&data)) {
                replies.push_back(event.subagent_id);
                check(event.elapsed >= reply->duration);
                if (parallel && event.subagent_id == 1)
                    check(reply->duration >= std::chrono::milliseconds(2));
                if (reply->status == ExecutionStatus::Failed) ++failed;
            }
            if (const auto* updated = std::get_if<BudgetUpdated>(&data)) totals.push_back(updated->budget.requests);
            if (const auto* child = std::get_if<SubagentFinished>(&data)) {
                check(child->requests == 1 && child->calls == 0);
                children.push_back(event.subagent_id);
            }
        }
        check(groups == (parallel ? 1u : 0u) && failed == (fail ? 1u : 0u));
        std::vector<std::size_t> order{0, 1, 2};
        if (!fail) order.push_back(0);
        check(starts == order && replies == order);
        check(fail ? children.empty() : children == std::vector<std::size_t>{1, 2});
        std::vector<std::size_t> expected{1};
        if (!parallel) expected.push_back(2);
        expected.push_back(3);
        if (!fail) expected.push_back(4);
        check(totals == expected);
        const auto& end = std::get<TurnFinished>(events.back().data);
        check(end.status == result.status && end.budget == runtime.last_usage()->budget.snapshot());
        check(end.budget.unconfirmed == (fail ? 1u : 0u));
    }
}
} // namespace（匿名命名空间）

int main() {
    exercise(false);
    exercise(true);
    adjacent_groups(1, 2);
    adjacent_groups(2, 3);
    adjacent_groups(3, 2);
    adjacent_groups(2, 1);
    adjacent_groups(2, 3, true);
    adjacent_groups(2, 3, true, true);
}
