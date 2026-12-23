#include "catalog/models_dev_pricing.h"
#include "support/check.h"

#include <nlohmann/json.hpp>

#include <limits>

namespace {
using namespace mint;
using Json = nlohmann::json;

using mint::test::check;

void standard_rates() {
    const auto price = models_dev_price(Json::parse(R"({"input":0.75,"cache_read":0.075,"output":4.5})")).value();
    check(price.input == 750 && price.cached == 75 && price.output == 4500 && !price.long_threshold);
    const auto fallback = models_dev_price(Json::parse(R"({"input":1.001,"output":0.00001})")).value();
    check(fallback.input == 1001 && fallback.cached == 1001 && fallback.output == 1 && !fallback.write);
    const auto precise = models_dev_price(Json::parse(R"({
        "input":0.0001,"cache_read":0,"cache_write":1.0010001,"output":9999.9999
    })")).value();
    check(precise.input == 1 && !precise.cached && precise.write == 1002 && precise.output == 10'000'000);
}

void context_rates() {
    // This v1 response publishes the same price in both tier formats. Only the explicit size applies.
    // 这个 v1 响应使用两种阶梯格式发布相同费率，实际仅采用显式阈值。
    const auto luna = models_dev_price(Json::parse(R"({
        "input":0.1,"output":0.5,"cache_read":0.01,"cache_write":0.125,
        "tiers":[{"input":0.2,"output":0.75,"cache_read":0.02,"cache_write":0.25,
                  "tier":{"type":"context","size":272000}}],
        "context_over_200k":{"input":0.2,"output":0.75,"cache_read":0.02,"cache_write":0.25}
    })")).value();
    check(luna.long_threshold == 272000 && luna.long_input_multiplier == 2 && luna.long_output_percent == 150);
    TurnBudget normal({.per_request = 16, .input = 300000, .price = luna});
    auto large = normal;
    normal.reserve(272000);
    large.reserve(272001);
    check(normal.snapshot().nano_usd == 272000 * 125 + 16 * 500);
    check(large.snapshot().nano_usd == 272001 * 250 + 16 * 750);
    large.settle({272001, 1, 3, 1}, true);
    check(large.snapshot().nano_usd == 271999 * 200 + 20 + 250 + 3 * 750);

    const auto haiku = models_dev_price(Json::parse(R"({
        "input":0.1,"output":0.5,"cache_read":0.01,"cache_write":0.125,
        "tiers":[{"input":0.5,"output":2.5,"cache_read":0.05,"cache_write":0.625,
                  "tier":{"type":"context","size":100000}}]
    })")).value();
    check(haiku.long_threshold == 100000 && haiku.long_input_multiplier == 5 && haiku.long_output_percent == 500);
    const auto legacy = models_dev_price(Json::parse(R"({
        "input":1,"cache_read":0.1,"output":1,
        "context_over_200k":{"input":2,"output":1.5001,"cache_read":0.2001,"cache_write":3.001}
    })")).value();
    check(legacy.long_threshold == 200000 && legacy.long_input_multiplier == 4 && legacy.long_output_percent == 151);
}

void invalid_rates() {
    for (const char* raw : {
             R"(null)", R"({})", R"({"input":0,"output":0})", R"({"input":1,"output":0})",
             R"({"input":1,"output":1,"cache_read":1.1})", R"({"input":1,"output":1,"cache_write":0})",
             R"({"input":1,"output":1,"context_over_200k":{}})", R"({"input":1,"output":1,"tiers":[]})",
             R"({"input":1,"output":1,"tiers":[null]})", R"({"input":1,"output":1,"tiers":[{},{}]})",
             R"({"input":1,"output":1,"tiers":[{"tier":{"type":"time","size":5},"input":2,"output":1}]})",
             R"({"input":1,"output":1,"cache_read":0,"context_over_200k":{"input":1,"output":1}})",
             R"({"input":1,"output":1,"cache_read":0.001,"context_over_200k":{"input":10000,"output":1}})"})
        check(!models_dev_price(Json::parse(raw)));

    for (const auto* field : {"input", "output", "cache_read", "cache_write"}) {
        auto cost = Json::parse(R"({"input":1,"output":2})");
        for (const auto& bad : Json::array({-1, 10000.001, "1", true, nullptr, std::numeric_limits<double>::infinity(),
                                            std::numeric_limits<double>::quiet_NaN()})) {
            cost[field] = bad;
            check(!models_dev_price(cost));
        }
    }
    auto cost = Json::parse(R"({"input":1,"output":1,"tiers":[{"tier":{"type":"context"},"input":2,"output":2}]})");
    for (const auto& bad : Json::array({-1, 0, 100.5, "100", 1'000'000'001})) {
        cost["tiers"][0]["tier"]["size"] = bad;
        check(!models_dev_price(cost));
    }
}
} // namespace（匿名命名空间）

int main() {
    standard_rates();
    context_rates();
    invalid_rates();
}
