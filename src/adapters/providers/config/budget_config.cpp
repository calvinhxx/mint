#include "budget_config.h"
#include "settings/env_config.h"
#include "settings/user_config.h"

#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint {

[[noreturn]] void budget_config::invalid(const char* name) {
    throw std::runtime_error(std::string("Invalid value for ") + name);
}

// Scale each digit directly to avoid rounding, and reject excess precision.
// 逐位换算为整数，避免舍入，并拒绝超出精度的小数。
std::uint64_t budget_config::decimal(const char* name, std::string_view text,
                                     std::uint64_t scale, std::uint64_t maximum) {
    return parse_decimal_scaled(name, text, scale, maximum);
}

Price parse_price(const char* price_var, std::string_view text) {
    const auto spec = parse_price_spec(price_var, text);
    Price price{spec.input, spec.cached, spec.output, spec.write};
    if (!price.valid()) budget_config::invalid(price_var);
    return price;
}

std::optional<Price> price_override(const char* name, const std::optional<std::string>& configured,
                                    std::optional<Price> inherited) {
    if (const auto* text = std::getenv(name)) return parse_price(name, text);
    if (configured) return parse_price(name, *configured);
    return inherited;
}

BudgetLimits budget_limits_from_env(const UserConfig& config) {
    BudgetLimits limits;
    limits.per_request = env_count("MINT_MAX_OUTPUT_TOKENS", config.max_output_tokens.value_or(limits.per_request),
                                   TurnBudget::minimum_output, 1'000'000);
    limits.input = env_count("MINT_TURN_INPUT_TOKENS", config.turn_input_tokens.value_or(limits.input),
                             1, 100'000'000);
    limits.output = env_count("MINT_TURN_OUTPUT_TOKENS", config.turn_output_tokens.value_or(limits.output),
                              TurnBudget::minimum_output, 100'000'000);
    limits.summary_nano_usd = env_usd("MINT_SUMMARY_USD", config.summary_usd).value_or(limits.summary_nano_usd);
    limits.nano_usd = env_usd("MINT_TURN_USD", config.turn_usd).value_or(limits.nano_usd);
    if (!limits.nano_usd) budget_config::invalid("MINT_TURN_USD");
    return limits;
}

} // namespace mint（命名空间结束）
