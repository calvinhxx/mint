#include "catalog/model_pricing.h"
#include "config/budget_config.h"
#include "support/check.h"
#include "support/environment.h"

#include <initializer_list>
#include <source_location>

namespace {
using namespace mint;

constexpr auto variable = "MINT_TEST_MODEL_PRICE";
constexpr auto openai = "https://api.openai.com/v1";
constexpr auto anthropic = "https://api.anthropic.com";
constexpr auto gateway = "https://gateway.invalid/v1";

using mint::test::check;

void expect(const Price& actual, const Price& expected) {
    check(actual.input == expected.input && actual.cached == expected.cached &&
          actual.output == expected.output && actual.write == expected.write &&
          actual.long_threshold == expected.long_threshold &&
          actual.long_input_multiplier == expected.long_input_multiplier &&
          actual.long_output_percent == expected.long_output_percent);
}

void rejected(auto operation, std::source_location where = std::source_location::current()) {
    const auto error = mint::test::expect_error(operation, where);
    check(error.find(variable) != error.npos, "Pricing error omitted its setting name", where);
}

void known_rates() {
    for (const auto* model : {"gpt-5.4-mini", "gpt-5.4-mini-2026-03-17"})
        expect(builtin_price(Api::Responses, model, openai).value(), {750, 75, 4500});
    expect(builtin_price(Api::Responses, "gpt-6-luna", openai).value(),
           {100, 10, 500, 125, 272000});
    expect(builtin_price(Api::Messages, "claude-haiku-5-5", anthropic).value(),
           {100, 10, 500, 125, 100000, 5, 500});
    for (const auto* model : {"", "gpt-5.4-mini-2026-03-18", "other", "claude-sonnet-5-5"})
        check(!builtin_price(Api::Responses, model, openai));
    for (const auto* endpoint : {gateway, anthropic, "https://api.openai.com/v1/"})
        check(!builtin_price(Api::Responses, "gpt-5.4-mini", endpoint));
    check(!builtin_price(Api::CompatibleResponses, "gpt-5.4-mini", openai));
    check(!builtin_price(Api::ChatCompletions, "gpt-5.4-mini", openai));
    check(!builtin_price(Api::Messages, "gpt-5.4-mini", openai));
    check(!builtin_price(Api::Messages, "claude-sonnet-5-5", gateway));
    check(!builtin_price(Api::Responses, "other", openai));
}

void gemini_rates() {
    constexpr auto flash = "gemini-3.1-flash-lite";
    expect(builtin_price(Api::Gemini, flash, google_base).value(), {250, 25, 1500});
    expect(builtin_price(Api::Gemini, "gemini-3.5-flash-lite", google_base).value(), {300, 30, 2500});
    check(!builtin_price(Api::Gemini, "gemini-3.1-flash-lite-preview", google_base));
    check(!builtin_price(Api::Gemini, flash, gateway));
    check(!builtin_price(Api::ChatCompletions, flash, google_base));

    const auto pro = builtin_price(Api::Gemini, "gemini-3.1-pro-preview", google_base).value();
    expect(pro, {2000, 200, 12000, 0, 200000, 2, 150});
    TurnBudget small({.per_request = 16, .input = 300000, .nano_usd = 1'000'000'000, .price = pro});
    auto large = small;
    small.reserve(200000);
    large.reserve(200001);
    check(small.snapshot().nano_usd == 200000 * 2000 + 16 * 12000);
    check(large.snapshot().nano_usd == 200001 * 4000 + 16 * 18000);
    // Cached input still selects the long tier and the thought share stays in billable output.
    // 已缓存输入仍参与阶梯选择，思考部分仍按输出计费。
    large.settle({200001, 200000, 13}, true);
    check(large.snapshot().nano_usd == 4000 + 200000 * 400 + 13 * 18000);
}

// Only the test process's own variable participates in the lookup.
// 仅使用测试进程专用的环境变量查询费率。
void overrides() {
    const mint::test::EnvVar rate(variable);
    const Price inherited{42, 0, 200, 50, 7000};
    const auto lookup = [&] {
        return price_override(variable, {}, inherited);
    };
    expect(lookup().value(), inherited);
    expect(price_override(variable, "1,0,2", inherited).value(), {1000, 0, 2000});
    rate.set("0.001,0.001,10000.000,0.001");
    expect(lookup().value(), {1, 1, 10000000, 1});
    rate.set("0,0,0");
    check(price_override(variable, {}).value().free());
    rate.set("1,0,2");
    expect(price_override(variable, "3,0,5", inherited).value(), {1000, 0, 2000});
    for (const auto* value : {"1,0", "1,,2", "1,2,3", "1,0,0", "0,0,1", "1,0,2,0", "1,0,2,3,4",
                              "1,0,2,", "1,0,2.0001", "10000.001,0,2", "-1,0,1", "18446744073709551616,0,1"}) {
        rate.set(value);
        rejected(lookup);
        rejected([] { price_override(variable, "1,0,2"); });
    }
    rate.set();
    expect(lookup().value(), inherited);
}
} // namespace（匿名命名空间）

int main() {
    known_rates();
    gemini_rates();
    overrides();
}
