#include "budget_config.h"
#include "providers/user_config.h"
#include "core/reasoning.h"

#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint {

[[noreturn]] void budget_config::invalid(const char* name) {
    throw std::runtime_error(std::string("Invalid value for ") + name);
}

namespace {

std::uint64_t integer(const char* name, std::string_view text) {
    if (text.empty()) budget_config::invalid(name);
    std::uint64_t value{};
    const auto end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || ptr != end) budget_config::invalid(name);
    return value;
}
} // namespace（匿名命名空间）

// Scale each digit directly to avoid rounding, and reject excess precision.
// 逐位换算为整数，避免舍入，并拒绝超出精度的小数。
std::uint64_t budget_config::decimal(const char* name, std::string_view text,
                                     std::uint64_t scale, std::uint64_t maximum) {
    const auto dot = text.find('.');
    const auto whole = integer(name, text.substr(0, dot));
    if (whole > maximum) invalid(name);
    auto value = whole * scale;
    if (dot == text.npos) return value;
    const auto fraction = text.substr(dot + 1);
    if (fraction.empty()) invalid(name);
    for (const char digit : fraction) {
        scale /= 10;
        if (!scale || digit < '0' || digit > '9' || (whole == maximum && digit != '0'))
            invalid(name);
        value += static_cast<std::uint64_t>(digit - '0') * scale;
    }
    return value;
}

std::size_t budget_env_count(const char* name, std::size_t fallback,
                             std::size_t minimum, std::size_t maximum) {
    const auto* text = std::getenv(name);
    if (!text) return fallback;
    const auto value = integer(name, text);
    if (value < minimum || value > maximum) budget_config::invalid(name);
    return static_cast<std::size_t>(value);
}

Price parse_price(const char* price_var, std::string_view text) {
    using budget_config::invalid;
    const auto first = text.find(',');
    if (first == text.npos) invalid(price_var);
    const auto second = text.find(',', first + 1);
    if (second == text.npos) invalid(price_var);
    // One dollar per million tokens equals 1,000 nanodollars per token.
    // 每百万 token 一美元，相当于每个 token 一千纳美元。
    const auto rate = [price_var](std::string_view field) {
        return budget_config::decimal(price_var, field, 1000, Price::maximum_rate / 1000);
    };
    const auto third = text.find(',', second + 1);
    Price price{rate(text.substr(0, first)), rate(text.substr(first + 1, second - first - 1)),
                rate(text.substr(second + 1, third - second - 1))};
    if (third != text.npos) {
        price.write = rate(text.substr(third + 1));
        if (!price.write && !price.free()) invalid(price_var);
    }
    if (!price.valid()) invalid(price_var);
    return price;
}

std::optional<Price> price_override(const char* name, const std::optional<std::string>& configured,
                                    std::optional<Price> inherited) {
    if (const auto* text = std::getenv(name)) return parse_price(name, text);
    if (configured) return parse_price(name, *configured);
    return inherited;
}

namespace {
std::optional<std::uint64_t> usd(const char* name, const std::optional<std::string>& configured) {
    if (const auto* text = std::getenv(name)) return budget_config::decimal(name, text, 1'000'000'000, 1000);
    if (configured) return budget_config::decimal(name, *configured, 1'000'000'000, 1000);
    return std::nullopt;
}
} // namespace（匿名命名空间）

std::optional<std::uint64_t> run_limit_from_env(const UserConfig* config) {
    return usd("MINT_RUN_USD", config ? config->run_usd : std::nullopt);
}

std::string reasoning_effort_from_env(const UserConfig* config) {
    if (const auto* text = std::getenv("MINT_REASONING_EFFORT"); text && *text) {
        const std::string_view value(text);
        if (!parse_reasoning_effort(value)) budget_config::invalid("MINT_REASONING_EFFORT");
        return std::string(value);
    }
    if (config && config->reasoning_effort) return *config->reasoning_effort;
    return {};
}

BudgetLimits budget_limits_from_env(const UserConfig& config) {
    BudgetLimits limits;
    limits.per_request = budget_env_count("MINT_MAX_OUTPUT_TOKENS", config.max_output_tokens.value_or(limits.per_request),
                                          TurnBudget::minimum_output, 1'000'000);
    limits.input = budget_env_count("MINT_TURN_INPUT_TOKENS", config.turn_input_tokens.value_or(limits.input),
                                    1, 100'000'000);
    limits.output = budget_env_count("MINT_TURN_OUTPUT_TOKENS", config.turn_output_tokens.value_or(limits.output),
                                     TurnBudget::minimum_output, 100'000'000);
    limits.summary_nano_usd = usd("MINT_SUMMARY_USD", config.summary_usd).value_or(limits.summary_nano_usd);
    limits.nano_usd = usd("MINT_TURN_USD", config.turn_usd).value_or(limits.nano_usd);
    if (!limits.nano_usd) budget_config::invalid("MINT_TURN_USD");
    return limits;
}

} // namespace mint（命名空间结束）
