#pragma once

#include "inference/budget.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mint {

struct UserConfig;

BudgetLimits budget_limits_from_env(const UserConfig& config);
Price parse_price(const char* name, std::string_view text);
std::optional<Price> price_override(const char* name, const std::optional<std::string>& configured,
                                    std::optional<Price> inherited = {});

namespace budget_config {
[[noreturn]] void invalid(const char* name);
std::uint64_t decimal(const char* name, std::string_view text, std::uint64_t scale, std::uint64_t maximum);
} // namespace budget_config（命名空间结束）

} // namespace mint（命名空间结束）
