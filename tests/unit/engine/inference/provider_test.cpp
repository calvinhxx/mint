#include "core/worker_group.h"
#include "inference/model_router.h"
#include "support/check.h"

#include <memory>
#include <stdexcept>
#include <utility>

namespace {
using namespace mint;
using mint::test::check;

// Exercise the router without HTTP, credentials, or provider-specific replay data.
// 不依赖 HTTP、密钥和服务商专有的回放格式，独立验证路由逻辑。
struct FakeProvider final : Provider {
    FakeProvider(std::string name, Price price) : Provider({std::move(name), "local", price}) {}
    std::string_view protocol() const override { return "local"; }
    void preflight() const override { ++checks; }
    ContextReport take_context() override { return {.bytes = std::exchange(context, 0)}; }
    ModelReply infer(const Turn&, TurnBudget& budget, std::size_t target) override {
        check(target == 8192);
        if (skip_reservation) return {"invalid", {}, {}};
        budget.reserve(100);
        if (double_reservation) budget.reserve(100);
        ++calls;
        ++context;
        if (fail) throw std::runtime_error("Provider offline");
        budget.settle({100, 50, 10}, true);
        return {profile().model, {}, {}};
    }
    mutable std::size_t checks = 0;
    std::size_t calls = 0;
    std::size_t context = 0;
    bool fail = false;
    bool skip_reservation = false;
    bool double_reservation = false;
};

void parallel_admission() {
    auto first = std::make_unique<FakeProvider>("first", Price{});
    auto second = std::make_unique<FakeProvider>("second", Price{});
    auto& a = *first;
    auto& b = *second;
    ModelRouter router(std::make_unique<FakeProvider>("main", Price{}), std::move(first),
                       {}, 8192, std::move(second));
    const auto pair = [&] {
        router(Turn{});
        run_group(2, {}, [&](std::size_t index, const auto& stopped) {
            Turn child{};
            child.subagent = true;
            child.subagent_id = index + 1;
            child.parallel_subagent = true;
            child.cancelled = stopped;
            auto result = router(child);
            check(result.text == (index ? "second" : "first"));
        });
    };
    // A provider missing reserve() must fail the pair and release the waiting sibling.
    // 服务适配器漏调 reserve() 时，应终止并发组并解除另一方的等待。
    a.skip_reservation = true;
    bool rejected = false;
    try {
        pair();
    } catch (const std::logic_error& error) {
        rejected = std::string_view(error.what()).find("without reserving") != std::string_view::npos;
    }
    check(rejected && b.calls == 0 && router.take_usage().budget.requests(true) == 0);
    a.skip_reservation = false;
    pair();
    // Observe both slots before the parent collects them. Resuming must not count them twice.
    // 主代理归并前读取两个槽位。恢复主代理后不能重复计费。
    const BudgetSnapshot joined{3, 0, 300, 150, 30, 258750, true};
    check(a.calls == 1 && b.calls == 1 && router.budget_snapshot() == joined);
    check(router.budget_snapshot() == joined && a.context == 1 && b.context == 1);
    Turn resumed{};
    resumed.steps.emplace_back();
    router(resumed);
    const auto final = router.budget_snapshot();
    check(final == BudgetSnapshot{4, 0, 400, 200, 40, 345000, true});
    const auto completed = router.take_usage();
    check(completed.budget.requests(true) == 2 && completed.budget.snapshot() == final);
    check(router.budget_snapshot() == BudgetSnapshot{});

    // A failed worker can cancel its sibling before or after the sibling reserves its request.
    // 工作线程失败时，另一线程可能尚未预留额度，也可能已经完成预留。
    b.fail = true;
    try {
        pair();
        throw std::logic_error("Expected a failed parallel request");
    } catch (const std::runtime_error&) {}
    const auto failed = router.budget_snapshot();
    check(failed.requests == 2 + (a.calls - 1) && failed.unconfirmed == 1);
    check(failed.reserved == ReservedUsage{100, 4091, 18484500});
    check(!failed.cache_complete && !failed.overrun);
    check(router.take_usage().budget.snapshot() == failed);
    check(router.budget_snapshot() == BudgetSnapshot{});
}
} // namespace（匿名命名空间）

int main() {
    parallel_admission();
    auto main_provider = std::make_unique<FakeProvider>("main", Price{1000, 100, 2000});
    auto child_provider = std::make_unique<FakeProvider>("child", Price{500, 0, 1000});
    auto& main = *main_provider;
    auto& child = *child_provider;
    ModelRouter router(std::move(main_provider), std::move(child_provider), {}, 8192);
    const auto routes = router.routes();
    check(routes.size() == 2 && routes[0].model == "main" && routes[1].model == "child");
    check(routes[1].protocol == "local" && routes[1].same_endpoint && routes[1].price.output == 1000);
    Turn parent{}, task{};
    task.subagent = true;
    check(router(parent).text == "main");
    check(router(task).text == "child");
    parent.steps.emplace_back();
    check(router(parent).text == "main");
    check(main.checks == 1 && child.checks == 1);
    auto completed = router.take_usage();
    check(completed.context.bytes == 2);
    check(!child.context && !main.context);
    check(completed.budget.snapshot().nano_usd == 185000);
    check(!router.take_usage().context.bytes);

    parent.steps.clear();
    router(parent);
    child.fail = true;
    try {
        router(task);
        throw std::logic_error("Failed child was retried");
    } catch (const std::runtime_error&) {}
    const auto pending = router.budget_snapshot();
    check(pending == BudgetSnapshot{2, 1, 200, 50, 4106, 4221000, false, false, {100, 4096, 4146000}});
    const auto interrupted = router.take_usage();
    check(interrupted.budget.snapshot() == pending);
    check(main.calls == 3 && child.calls == 2);
    check(interrupted.budget.requests(false) == 1 && interrupted.budget.requests(true) == 1);
    check(interrupted.budget.role_snapshot(true).unconfirmed == 1);
    check(interrupted.budget.role_snapshot(false).unconfirmed == 0);

    for (bool delegated : {false, true}) {
        auto& provider = delegated ? child : main;
        provider.fail = false;
        for (bool missing : {true, false}) {
            provider.skip_reservation = missing;
            provider.double_reservation = !missing;
            bool rejected = false;
            try {
                router(delegated ? task : parent);
            } catch (const std::logic_error& error) {
                rejected = std::string_view(error.what()).find("reserv") != std::string_view::npos;
            }
            check(rejected && router.take_usage().budget.requests(delegated) == (missing ? 0u : 2u));
        }
    }
}
