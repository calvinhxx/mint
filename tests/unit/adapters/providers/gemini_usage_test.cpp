#include "google/gemini_usage.h"
#include "support/check.h"

#include <nlohmann/json.hpp>

#include <limits>

namespace {
using namespace mint;
using mint::test::check;
using mint::test::expect_error;
using Json = nlohmann::json;

TurnBudget pending() {
    TurnBudget budget({.per_request = 64, .price = {1000, 100, 2000, 1250}});
    check(budget.reserve(256) == 64);
    return budget;
}

Json counts() {
    return {{"promptTokenCount", 100u}, {"cachedContentTokenCount", 40u}, {"toolUsePromptTokenCount", 10u},
            {"candidatesTokenCount", 5u}, {"thoughtsTokenCount", 3u}, {"totalTokenCount", 118u}};
}

BudgetSnapshot account(const Json& counters, bool complete = true, bool has_output = true) {
    auto budget = pending();
    GeminiUsage usage;
    usage.observe({{"usageMetadata", counters}});
    usage.finish(budget, complete, has_output);
    return budget.snapshot();
}

void pricing() {
    const auto billed = account(counts());
    check(billed.input == 110 && billed.cached == 40 && billed.output == 8 && billed.cache_complete);
    // Cache reads belong to the original prompt. Unclassified writes use the higher rate.
    // 缓存命中已包含在原始提示中。未分类的写入按较高费率计费。
    check(!billed.unconfirmed && billed.nano_usd == 70 * 1250 + 40 * 100 + 8 * 2000);
    auto uncached = counts();
    uncached.erase("cachedContentTokenCount");
    const auto plain = account(uncached);
    check(!plain.unconfirmed && !plain.cache_complete && plain.nano_usd == 110 * 1250 + 8 * 2000);
    uncached["cachedContentTokenCount"] = 0u;
    check(account(uncached).cache_complete);

    const auto thinking = account({{"promptTokenCount", 20u}, {"thoughtsTokenCount", 64u}, {"totalTokenCount", 84u}});
    check(!thinking.unconfirmed && thinking.output == 64);
    const Json blocked{{"promptTokenCount", 20u}, {"totalTokenCount", 20u}};
    check(account(blocked).unconfirmed == 1);
    check(!account(blocked, true, false).unconfirmed);
}

void incomplete() {
    const auto held = pending().snapshot();
    check(account(nullptr) == held && account(counts(), false) == held);
    for (const auto* key : {"promptTokenCount", "totalTokenCount", "candidatesTokenCount",
                            "thoughtsTokenCount", "toolUsePromptTokenCount"}) {
        auto bad = counts();
        bad.erase(key);
        check(account(bad) == held);
    }
    for (const auto& invalid : {Json(nullptr), Json(-1), Json(0.5), Json("3")}) {
        auto bad = counts();
        bad["thoughtsTokenCount"] = invalid;
        check(account(bad) == held);
    }
    auto bad = counts();
    bad["cachedContentTokenCount"] = 101u;
    check(account(bad) == held);
    bad = counts();
    bad["totalTokenCount"] = 119u;
    check(account(bad) == held);
    const auto partial = account({{"promptTokenCount", 300u}, {"cachedContentTokenCount", 180u}});
    check(partial.unconfirmed == 1 && partial.reserved.input == 300 && partial.cached == 0);
}

void stream() {
    auto budget = pending();
    GeminiUsage usage;
    usage.observe({{"usageMetadata", {{"promptTokenCount", 100u}, {"candidatesTokenCount", 1u},
                                      {"totalTokenCount", 101u}}}});
    usage.observe({{"usageMetadata", counts()}});
    usage.observe({{"usageMetadata", counts()}});
    usage.finish(budget, true, true);
    check(budget.snapshot() == account(counts()));

    // A provisional snapshot followed by output alone cannot settle a stream.
    // 临时计数之后只有输出而没有最终用量时，不得结算流式请求。
    budget = pending();
    usage.observe(Json::object());
    usage.finish(budget, true, true);
    check(budget.snapshot() == pending().snapshot());

    auto decreasing = counts();
    decreasing["cachedContentTokenCount"] = 30u;
    usage.observe({{"usageMetadata", decreasing}});
    usage.finish(budget, true, true);
    check(budget.snapshot() == pending().snapshot());
}

void overrun() {
    const auto excess = [](const Json& counters) {
        auto budget = pending();
        GeminiUsage usage;
        usage.observe({{"usageMetadata", counters}});
        usage.observe({{"usageMetadata", counts()}});
        expect_error([&] { usage.finish(budget, true, true); });
        check(budget.snapshot().overrun);
        expect_error([&] { budget.reserve(16); });
    };
    excess({{"candidatesTokenCount", 60u}, {"thoughtsTokenCount", 5u}});
    excess({{"cachedContentTokenCount", 100001u}, {"promptTokenCount", -1}});
    excess({{"promptTokenCount", 99999u}, {"toolUsePromptTokenCount", 2u}});
    excess({{"thoughtsTokenCount", std::numeric_limits<std::uint64_t>::max()}});
    expect_error([] { account({{"promptTokenCount", 100u}, {"totalTokenCount", 165u}}); });
    expect_error([] { account({{"candidatesTokenCount", 60u}, {"totalTokenCount", 100061u}}); });
    expect_error([] { account({{"totalTokenCount", 100065u}}, false); });
}
} // namespace（匿名命名空间）

int main() {
    pricing();
    incomplete();
    stream();
    overrun();
}
