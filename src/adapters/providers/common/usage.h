#pragma once

#include "common/api.h"
#include "inference/budget.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <optional>

namespace mint {

std::optional<std::uint64_t> token_count(const nlohmann::json& object, const char* key);
// Return consistent counters even for a failed attempt, but only settle completed responses.
// 即使尝试失败也返回一致的用量计数，但仅对已完成的响应结算。
std::optional<Usage> account_openai_usage(const nlohmann::json& response, TurnBudget& budget, Api api,
                                         bool complete, bool has_output);

} // namespace mint（命名空间结束）
