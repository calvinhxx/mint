#include "inference/budget.h"
#include "support/check.h"

#include <limits>
#include <stdexcept>

namespace {
using mint::BudgetLimits;
using mint::BudgetSnapshot;
using mint::TurnBudget;

using mint::test::check;
using mint::test::expect_error;

// Check both sides of each boundary on copies, leaving the original budget intact.
// 在副本上检查额度边界两侧的行为，保留原预算状态。
void room(const TurnBudget& budget, std::uint64_t expected) {
    const auto before = budget.snapshot();
    check(budget.input_room() == expected && budget.input_room() == expected);
    check(budget.snapshot() == before);
    if (expected) check(TurnBudget(budget).reserve(expected) >= 16);
    expect_error([&] { TurnBudget(budget).reserve(expected + 1); });
}

void estimates() {
    // Do not extrapolate a past cache discount. Include write premiums and the run balance.
    // 不外推历史缓存优惠。计入缓存写入溢价和本次运行的余额。
    BudgetLimits limits{.input = 800, .output = 300, .nano_usd = 3000, .price = {2, 1, 5, 4, 100}};
    TurnBudget budget(limits, 1200);
    budget.reserve(100);
    budget.settle({.input = 100, .cached = 100, .output = 20}, true);
    const auto before = budget.snapshot();
    check(before.nano_usd == 200);
    check(before.estimate_requests(budget.limits(), 100, 20) == 2);
    check(before.estimate_requests(budget.limits(), 101, 20) == 1);
    check(before.estimate_requests(budget.limits(), 0, 20) == 0);
    check(before.estimate_requests(budget.limits(), 100, 300) == 0);
    check(budget.snapshot() == before);
    limits.price = {0, 0, 0};
    check(before.estimate_requests(limits, 100, 20) == 7);
    check(before.estimate_requests(limits, 1, 70) == 4);
    check(BudgetSnapshot{.overrun = true}.estimate_requests(limits, 1, 1) == 0);
}

void validation() {
    const auto invalid = [](auto operation) {
        try { operation(); }
        catch (const std::invalid_argument&) { return; }
        throw std::logic_error("Invalid budget accepted");
    };
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    for (auto price : {mint::Price{1, 0, 1, 0, 20, 0, 100}, mint::Price{1, 0, 1, 0, 20, 1, 0},
                       mint::Price{1, 0, 1, 0, 20, max, 100}, mint::Price{1, 0, 1, 0, 20, 1, max},
                       mint::Price{1, 0, 1, mint::Price::maximum_rate, 20}, mint::Price{max, 0, 1}}) {
        check(!price.valid());
        invalid([&] { TurnBudget bad({.price = price}); });
        TurnBudget existing;
        invalid([&] { existing.select_price(price, false); });
        check(existing.reserve(20) == 4096);
    }
    invalid([] { TurnBudget bad({.per_request = 15, .price = {0, 0, 0}}); });
    invalid([] { TurnBudget bad({.output = 0}); });
    invalid([&] { TurnBudget bad({.input = max}); });
    TurnBudget local({.per_request = 16, .input = 1, .output = 16, .nano_usd = 0, .price = {0, 0, 0}});
    check(local.reserve(1) == 16);
    auto child = local.child_budget(true, false);
    expect_error([&] { child.reserve(1); });
}

void summary_limits() {
    TurnBudget parent({.input = 1000, .output = 200, .nano_usd = 3000,
                       .price = {1, 0, 2}, .summary_nano_usd = 500}, 720);
    parent.reserve(100);
    parent.settle({100, 20, 50}, true);
    auto summary = parent.summary_budget();
    check(summary.cost_limit() == 500 && summary.reserve(300) == 100);
    summary.settle({200, 100, 30}, true);
    parent.include_summary(summary);
    check(parent.summary_snapshot() == BudgetSnapshot{1, 0, 200, 100, 30, 160, true});
    check(parent.snapshot() == BudgetSnapshot{2, 0, 300, 120, 80, 340, true});
    room(parent, 348);

    // Pending primary charges survive a confirmed summary, and vice versa.
    // 摘要确认结算后主请求的未确认预留仍需保留，反之亦然。
    TurnBudget pending({.per_request = 80, .input = 160, .output = 100, .price = {1, 0, 2}});
    pending.reserve(100);
    auto limited = pending.summary_budget();
    check(limited.reserve(60) == 20);
    limited.settle({50, 0, 20}, true);
    pending.include_summary(limited);
    check(pending.snapshot() == BudgetSnapshot{2, 1, 150, 0, 100, 350, false, false, {100, 80, 260}});
    check(!pending.summary_snapshot().unconfirmed);
    room(pending, 0);

    TurnBudget exceeded({.price = {1, 0, 1}, .summary_nano_usd = 150});
    auto note = exceeded.summary_budget();
    check(note.reserve(100) == 50);
    expect_error([&] { note.settle({100, 0, 51}, true); });
    exceeded.include_summary(note);
    check(!exceeded.snapshot().overrun && exceeded.summary_snapshot().overrun);
    check(exceeded.snapshot().nano_usd == 151);
    TurnBudget shared({.price = {1, 0, 1}, .summary_nano_usd = 150}, 150);
    auto overflow = shared.summary_budget();
    overflow.reserve(100);
    expect_error([&] { overflow.settle({100, 0, 51}, true); });
    shared.include_summary(overflow);
    check(shared.snapshot().overrun && shared.summary_snapshot().overrun);
    TurnBudget partial({.input = 1000});
    partial.reserve(200);
    expect_error([&] { partial.settle_output(1001, 0); });
    check(partial.snapshot().overrun && partial.snapshot().reserved.input == 1001);

    TurnBudget standard({.price = {1, 0, 1}});
    auto once = standard.summary_budget();
    check(once.output_limit() == 512 && once.input_room() == 16384);
    once.reserve(110);
    try {
        once.reserve(90);
        throw std::runtime_error("Two summary requests accepted");
    } catch (const std::logic_error&) {}
    standard.include_summary(once);
    check(standard.summary_snapshot().reserved == standard.snapshot().reserved);
}

void token_limits() {
    TurnBudget budget({.per_request = 16, .input = 1000, .output = 32});
    check(budget.snapshot() == BudgetSnapshot{});
    room(budget, 1000);
    budget.reserve(800);
    check(budget.snapshot() == BudgetSnapshot{1, 1, 800, 0, 16, 672000, false, false, {800, 16, 672000}});
    check(budget.limits().input == 1000 && budget.limits().output == 32);
    room(budget, 200);
    budget.settle({600, 600, 16}, true);
    check(budget.snapshot() == BudgetSnapshot{1, 0, 600, 600, 16, 117000, true});
    room(budget, 400);
    budget.reserve(400);
    room(budget, 0);
    budget.settle({1, 0, 1}, false);
    check(budget.snapshot() == BudgetSnapshot{2, 0, 601, 600, 17, 122250, false});
    room(budget, 0);
}

void model_limits() {
    TurnBudget budget({.per_request = 100, .output = 150, .price = {10, 1, 30}});
    check(budget.reserve(40, 16) == 16);
    check(budget.snapshot().reserved == mint::ReservedUsage{40, 16, 880});
    auto partial = budget;
    expect_error([&] { partial.check_partial_usage(40, 17); });
    auto complete = budget;
    expect_error([&] { complete.settle({40, 0, 17}, true); });
    check(partial.snapshot().overrun && complete.snapshot().overrun);

    // A different model cannot raise the configured or remaining turn limit.
    // 换用另一模型时，不能提高已配置的上限或剩余轮次额度。
    budget.settle({40, 0, 16}, true);
    check(budget.reserve(40, 1000) == 100);
    budget.settle({40, 0, 100}, true);
    check(budget.reserve(40, 80) == 34);
    TurnBudget paid({.nano_usd = 1000, .price = {10, 1, 30}});
    check(paid.reserve(40, 80) == 20);

    bool admitted = false;
    auto child = TurnBudget().child_budget(true, false, [&] { admitted = true; });
    child.select_price({0, 0, 0}, true);
    expect_error([&] { child.reserve(40, 0); });
    expect_error([&] { child.reserve(40, 15); });
    check(!admitted && child.snapshot() == BudgetSnapshot{});
    check(child.reserve(40, 16) == 16 && admitted);
    check(child.snapshot().reserved == mint::ReservedUsage{40, 16, 0});
}

void run_limits() {
    const BudgetLimits limits{.nano_usd = 2000, .price = {10, 1, 30}};
    TurnBudget first(limits, 3000);
    check(first.cost_limit() == 2000);
    room(first, 152);
    TurnBudget last(limits, 880);
    check(last.cost_limit() == 880);
    room(last, 40);
    check(last.reserve(40) == 16);
    last.settle({40, 20, 10}, true);
    check(last.snapshot().nano_usd == 520);
    room(last, 0);

    // Accumulate disjoint turns, including a missing report and a rejected turn with no requests.
    // 累计相互独立的轮次，其中包含用量缺失和未发送请求就被拒绝的轮次。
    BudgetSnapshot sum;
    sum += last.snapshot();
    sum += BudgetSnapshot{};
    check(sum == last.snapshot());
    first.reserve(20);
    sum += first.snapshot();
    check(!sum.cache_complete && sum.cached == 20 && sum.requests == 2 && sum.unconfirmed == 1);
    check(sum.nano_usd == 520 + sum.reserved.nano_usd && sum.reserved == first.snapshot().reserved);
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    sum += BudgetSnapshot{.nano_usd = max, .reserved = {.nano_usd = max}};
    check(sum.nano_usd == max && sum.reserved.nano_usd == max);
}

void cost_limits() {
    BudgetLimits limits{.per_request = 20, .nano_usd = 2000, .price = {10, 1, 30}};
    TurnBudget budget(limits);
    room(budget, 152);
    check(budget.reserve(40) == 20);
    room(budget, 52);
    budget.settle({20, 21, 5}, true);
    room(budget, 52);

    // A later report cannot release an earlier unconfirmed reservation.
    // 后续请求的用量报告不能释放此前未确认的预留量。
    auto missing = budget;
    missing.reserve(40);
    missing.settle({20, 10, 5}, true);
    check(missing.snapshot().reserved == mint::ReservedUsage{40, 20, 1000});
    room(missing, 26);

    // Only confirmed cache hits from a previous request lower the cost.
    // 只有先前请求中已经确认的缓存命中才能降低费用。
    auto uncached = budget;
    uncached.settle({20, 0, 5}, false);
    room(uncached, 117);
    budget.settle({20, 10, 5}, true);
    room(budget, 126);
    check(budget.reserve(126) == 16);
    room(budget, 0);

    --limits.nano_usd;
    room(TurnBudget(limits), 151);
    limits.nano_usd = 16 * 30 - 1;
    room(TurnBudget(limits), 0);
}

void overrun() {
    TurnBudget budget({.per_request = 16});
    budget.reserve(100);
    expect_error([&] { budget.settle({1, 0, 17}, true); });
    check(budget.snapshot() == BudgetSnapshot{1, 0, 1, 0, 17, 77250, true, true});
    room(budget, 0);
}

constexpr mint::Price main_rate{2000, 500, 4000};
constexpr mint::Price child_rate{500, 0, 1000};
constexpr BudgetLimits mixed{.per_request = 200, .nano_usd = 2'000'000, .price = main_rate};

void mixed_prices() {
    TurnBudget budget(mixed);
    room(budget, 968);
    check(budget.reserve(100) == 200);
    check(budget.requests(false) == 1 && budget.requests(true) == 0);

    // Select the next role before settling the previous one. Each charge keeps its own rate.
    // 在上次请求结算前切换角色。每笔费用都保留各自的单价。
    budget.select_price(child_rate, true);
    room(budget, 1968);
    budget.settle({80, 40, 20}, true);
    room(budget, 3608);
    check(budget.reserve(2000) == 200);
    budget.select_price(main_rate, false);
    room(budget, 278);
    budget.settle({1600, 600, 80}, true);
    room(budget, 588);
    check(budget.requests(false) == 1 && budget.requests(true) == 1);
    check(budget.role_snapshot(false) == BudgetSnapshot{1, 0, 80, 40, 20, 180000, true});
    check(budget.role_snapshot(true) == BudgetSnapshot{1, 0, 1600, 600, 80, 580000, true});
    check(budget.snapshot() == BudgetSnapshot{2, 0, 1680, 640, 100, 760000, true});
    check(budget.reserve(500) == 60);
    room(budget, 0);
    budget.settle({480, 80, 20}, true);
    check(budget.role_snapshot(false).nano_usd == 1'100'000);
    check(budget.snapshot().nano_usd == 1'680'000 && budget.cost_limit() == 2'000'000);
}

void missing_usage() {
    TurnBudget budget(mixed);
    budget.reserve(100);
    budget.select_price(child_rate, true);
    budget.reserve(100);
    budget.settle({100, 100, 10}, true);
    room(budget, 1948);
    check(budget.role_snapshot(false) ==
          BudgetSnapshot{1, 1, 100, 0, 200, 1000000, false, false, {100, 200, 1000000}});
    check(budget.role_snapshot(true) == BudgetSnapshot{1, 0, 100, 100, 10, 10000, true});
    check(budget.snapshot() == BudgetSnapshot{2, 1, 200, 100, 210, 1010000, false, false, {100, 200, 1000000}});
    budget.select_price(main_rate, false);
    room(budget, 463);
}

void confirmed_output() {
    // The input lower bound crosses the pricing tier. The confirmed output must use that same tier.
    // 已知输入下界跨越了计价档位，已确认输出应采用相同档位。
    TurnBudget budget({.per_request = 100, .price = {1000, 100, 2000, 1500, 150}});
    budget.reserve(100);
    budget.select_price(child_rate, true);
    budget.settle_output(200, 10);
    check(budget.snapshot() == BudgetSnapshot{1, 1, 200, 0, 10, 630000, false, false, {200, 0, 600000}});
    check(budget.role_snapshot(false) == budget.snapshot());
    auto later = budget;
    later.reserve(50);
    check(later.snapshot().reserved == mint::ReservedUsage{250, 100, 725000});
    later.settle({50, 10, 8}, true);
    check(later.snapshot().reserved == mint::ReservedUsage{200, 0, 600000});
    check(later.snapshot().nano_usd == 658000);
    budget.settle({120, 20, 10, 0}, true);
    check(budget.snapshot() == BudgetSnapshot{1, 0, 120, 20, 10, 122000, true});
}

void shared_limits() {
    auto limits = mixed;
    limits.input = 120;
    limits.output = 110;
    TurnBudget budget(limits);
    check(budget.reserve(80) == 110);
    budget.settle({80, 0, 90}, true);
    budget.select_price(child_rate, true);
    room(budget, 40);
    check(budget.reserve(40) == 20);
    budget.settle({40, 0, 20}, false);
    budget.select_price(main_rate, false);
    room(budget, 0);
    check(budget.role_snapshot(false).cache_complete && budget.role_snapshot(false).cached == 0);
    check(!budget.role_snapshot(true).cache_complete);

    // A larger than estimated input can overrun the shared cost cap at settlement.
    // 结算时，实际输入大于预估值可能导致共享费用超限。
    TurnBudget over(mixed);
    over.reserve(100);
    over.settle({100, 0, 200}, true);
    over.select_price(child_rate, true);
    over.reserve(100);
    over.select_price(main_rate, false);
    expect_error([&] { over.settle({2001, 0, 1}, true); });
    room(over, 0);
    check(over.role_snapshot(true).nano_usd == 1'001'500);
}

void cache_writes_and_tiers() {
    const mint::Price price{100, 10, 500, 125, 272000};
    TurnBudget budget({.input = 1000000, .price = price});
    budget.reserve(1000);
    budget.settle({1000, 400, 100, 200}, true);
    check(budget.role_snapshot(false).nano_usd == 119000);
    budget.select_price(price, true);
    budget.reserve(1000);
    budget.settle({1000, 400, 100}, true);
    check(budget.role_snapshot(true).nano_usd == 129000);
    budget.reserve(1000);
    budget.settle({1000, 400, 100, 601}, true);
    check(budget.role_snapshot(true).unconfirmed == 1);

    // A long request reprices the entire request. Do not apply this multiplier to the whole turn.
    // 长上下文费率适用于该次请求的全部内容，不能将倍率应用于整轮提问。
    BudgetLimits limits{.input = 1000000, .nano_usd = 272001 * 250 + 16 * 750, .price = price};
    room(TurnBudget(limits), 272001);
    --limits.nano_usd;
    room(TurnBudget(limits), 272000);
    TurnBudget large({.input = 1000000, .price = price});
    large.reserve(300000);
    large.settle({272001, 1, 100, 0}, true);
    check(large.role_snapshot(false).nano_usd == 54'475'020);

    const mint::Price haiku{100, 10, 500, 125, 100000, 5, 500};
    BudgetLimits tiered{.input = 1000000, .nano_usd = 100001 * 625 + 16 * 2500, .price = haiku};
    room(TurnBudget(tiered), 100001);
    --tiered.nano_usd;
    room(TurnBudget(tiered), 100000);
    TurnBudget standard(tiered), long_request(tiered);
    standard.reserve(100000);
    standard.settle({100000, 20000, 16, 40000}, true);
    check(standard.role_snapshot(false).nano_usd == 9'208'000);
    long_request.reserve(100000);
    long_request.settle({100001, 20000, 16, 40000}, true);
    check(long_request.role_snapshot(false).nano_usd == 46'040'500);
}

void child_shares() {
    TurnBudget parent({.per_request = 80, .input = 1001, .output = 143,
                       .price = {1000, 100, 2000}});
    parent.reserve(200);
    parent.settle({200, 0, 20}, true);
    auto first = parent.child_budget(true, false);
    auto second = parent.child_budget(true, true);
    first.select_price({1000, 100, 2000}, true);
    second.select_price({500, 100, 1000}, true);
    room(first, 401);
    room(second, 400);
    check(first.reserve(401) == 62);
    check(second.reserve(400) == 61);
    first.settle({200, 100, 30}, true);
    // Only confirmed savings return to the parent. The second child has no usage report.
    // 仅将已确认的节省额度返还主代理，第二个子代理没有用量报告。
    parent.include_child(second, true);
    parent.include_child(first, false);
    room(parent, 201);
    check(parent.child_snapshot(false) == BudgetSnapshot{1, 0, 200, 100, 30, 170000, true});
    check(parent.child_snapshot(true) == BudgetSnapshot{1, 1, 400, 0, 61, 261000, false, false, {400, 61, 261000}});
    check(parent.requests(true) == 2);
    check(parent.snapshot() == BudgetSnapshot{3, 1, 800, 100, 111, 671000, false, false, {400, 61, 261000}});
    auto both = parent.child_snapshot(false);
    both += parent.child_snapshot(true);
    check(parent.role_snapshot(true) == both && parent.role_snapshot(false).nano_usd == 240000);
    check(parent.reserve(201) == 32);

    TurnBudget odd({.nano_usd = 301, .price = {1, 0, 1}});
    room(odd.child_budget(true, false), 135);
    room(odd.child_budget(true, true), 134);
    room(odd.child_budget(false, true), 285);
    auto exceeded = odd.child_budget(true, true);
    exceeded.reserve(134);
    expect_error([&] { exceeded.settle({135, 0, 16}, true); });
    odd.include_child(exceeded, true);
    check(odd.snapshot().overrun);
    room(odd, 0);

    TurnBudget incomplete({.per_request = 100, .input = 400, .nano_usd = 500000,
                           .price = {1000, 0, 1000}});
    incomplete.reserve(100);
    incomplete.check_partial_usage(350, 20);
    room(incomplete, 34);
    check(incomplete.snapshot().reserved == mint::ReservedUsage{350, 100, 450000});
    check(incomplete.snapshot().unconfirmed == 1 && incomplete.limits().output == 8192);
    expect_error([&] { incomplete.check_partial_usage(401, 20); });
    room(incomplete, 0);

    // Overruns must throw BudgetExceeded and detect output limit breaches in adjust_pending().
    // 超限必须抛出 BudgetExceeded，并在 adjust_pending() 中检查输出总量上限。
    TurnBudget out_over({.per_request = 100, .input = 400, .output = 120, .nano_usd = 1'000'000,
                         .price = {100, 0, 100}});
    out_over.reserve(100);
    out_over.settle({100, 0, 80}, true);
    out_over.reserve(100, 40);
    bool threw_budget_exceeded = false;
    try {
        out_over.settle_output(100, 41);
    } catch (const mint::BudgetExceeded&) {
        threw_budget_exceeded = true;
    }
    check(threw_budget_exceeded);
    threw_budget_exceeded = false;
    try {
        static_cast<void>(out_over.child_budget(false, false));
    } catch (const mint::BudgetExceeded&) {
        threw_budget_exceeded = true;
    }
    check(threw_budget_exceeded);

    // N-way child budget partitioning distributes remainders evenly without overspending.
    // N 路子预算均匀分配余数且不超支。
    TurnBudget four_way({.per_request = 100, .input = 1003, .output = 202,
                         .nano_usd = 1'000'003, .price = {1, 0, 1}});
    std::uint64_t sum_in = 0, sum_out = 0, sum_usd = 0;
    for (std::size_t slot = 0; slot < 4; ++slot) {
        auto share = four_way.child_budget_share(4, slot);
        sum_in += share.limits().input;
        sum_out += share.limits().output;
        sum_usd += share.limits().nano_usd;
        check(share.limits().input == (slot < 3 ? 251u : 250u));
        check(share.limits().output == (slot < 2 ? 51u : 50u));
        check(share.limits().nano_usd == (slot < 3 ? 250001u : 250000u));
    }
    check(sum_in == 1003 && sum_out == 202 && sum_usd == 1'000'003);
    bool threw_invalid_slot = false;
    try {
        static_cast<void>(four_way.child_budget_share(4, 4));
    } catch (const std::invalid_argument&) {
        threw_invalid_slot = true;
    }
    check(threw_invalid_slot);

    // Multi-slot child tallies (>2 slots) remain distinct and aggregate cleanly into parent totals.
    // 超过 2 个槽位的子代理账本保持独立，并能正确汇总到主预算。
    TurnBudget multi({.per_request = 100, .input = 1000, .output = 400, .nano_usd = 100000, .price = {1, 0, 2}});
    std::vector<TurnBudget> workers;
    for (std::size_t slot = 0; slot < 4; ++slot)
        workers.push_back(multi.child_budget_share(4, slot));
    for (std::size_t slot = 0; slot < 4; ++slot) {
        auto& worker = workers[slot];
        worker.select_price({1, 0, 2}, true);
        check(worker.reserve(50) == 100);
        worker.settle({40 + slot, 0, 10 + slot}, true);
        multi.include_child(worker, slot);
    }
    check(multi.requests(true) == 4);
    for (std::size_t slot = 0; slot < 4; ++slot) {
        const auto snap = multi.child_snapshot(slot);
        check(snap.requests == 1 && snap.input == 40 + slot && snap.output == 10 + slot);
        check(snap.nano_usd == (40 + slot) + 2 * (10 + slot));
    }
    check(multi.child_snapshot(std::size_t{4}) == BudgetSnapshot{});
    check(multi.snapshot().input == 166 && multi.snapshot().output == 46);
}

void unknown_price() {
    // Unknown prices charge zero USD, mark unpriced flags, and still enforce token limits strictly.
    // 未知价格费用记为零并标记 unpriced，同时仍严格执行 token 上限。
    const auto unknown = mint::Price::unknown_rate();
    check(unknown.valid() && unknown.unpriced() && !unknown.free());
    TurnBudget budget({.per_request = 64, .input = 120, .output = 80, .nano_usd = 1, .price = unknown});
    room(budget, 120);
    check(budget.reserve(100) == 64);
    check(budget.unpriced() && budget.snapshot().unpriced && budget.snapshot().nano_usd == 0);
    check(budget.snapshot().reserved.nano_usd == 0 && budget.snapshot().reserved.input == 100);
    budget.settle({90, 0, 40}, true);
    check(budget.unpriced() && budget.snapshot().unpriced && budget.snapshot().nano_usd == 0);
    check(budget.snapshot().input == 90 && budget.snapshot().output == 40);
    room(budget, 30);
    expect_error([&] { static_cast<void>(budget.reserve(31)); });
    check(budget.reserve(30) == 40);
    expect_error([&] { budget.settle({30, 0, 41}, true); });
    check(budget.snapshot().overrun && budget.snapshot().unpriced && budget.snapshot().nano_usd == 0);

    // Unpriced estimates are bounded only by token limits.
    // 未知价格下的请求数估算仅受 token 上限约束。
    check(BudgetSnapshot{}.estimate_requests(budget.limits(), 30, 20) == 4);

    // Unpriced child propagates flag to parent without affecting priced parent charges.
    // 未定价子代理会将 unpriced 标记传递至主预算，且不影响已定价主请求的计费。
    TurnBudget parent({.per_request = 50, .input = 500, .output = 200, .nano_usd = 50000, .price = {10, 0, 20}});
    parent.reserve(20);
    parent.settle({20, 0, 10}, true);
    check(!parent.unpriced() && parent.snapshot().nano_usd == 400);
    auto child = parent.child_budget_share(3, 2);
    child.select_price(unknown, true);
    child.reserve(50);
    child.settle({50, 0, 10}, true);
    parent.include_child(child, std::size_t{2});
    check(parent.unpriced() && parent.snapshot().unpriced && parent.child_snapshot(std::size_t{2}).unpriced);
    check(!parent.role_snapshot(false).unpriced && parent.snapshot().nano_usd == 400);
}

void release_pending_hold() {
    // release_pending() reverses an unsettled hold cleanly and is idempotent.
    // release_pending() 干净地回滚未结算预留，且重复调用或结算后调用均为幂等空操作。
    TurnBudget budget({.per_request = 64, .input = 200, .output = 128, .nano_usd = 50000, .price = {10, 0, 20}});
    budget.reserve(80);
    check(budget.snapshot().requests == 1 && budget.snapshot().unconfirmed == 1);
    budget.release_pending();
    check(budget.snapshot() == BudgetSnapshot{});
    budget.release_pending();
    check(budget.snapshot() == BudgetSnapshot{});
    budget.reserve(50);
    budget.settle({40, 0, 10}, true);
    const auto settled = budget.snapshot();
    budget.release_pending();
    check(budget.snapshot() == settled);
}
} // namespace（匿名命名空间）

int main() {
    estimates();
    validation();
    summary_limits();
    token_limits();
    model_limits();
    run_limits();
    cost_limits();
    overrun();
    mixed_prices();
    missing_usage();
    confirmed_output();
    shared_limits();
    cache_writes_and_tiers();
    child_shares();
    unknown_price();
    release_pending_hold();
}
