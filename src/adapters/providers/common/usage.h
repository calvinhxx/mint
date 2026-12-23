#pragma once

#include "common/api.h"
#include "inference/budget.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <optional>

namespace mint {

std::optional<std::uint64_t> token_count(const nlohmann::json& object, const char* key);
void account_openai_usage(const nlohmann::json& response, TurnBudget& budget, Api api,
                          bool complete, bool has_output);

} // namespace mint（命名空间结束）
