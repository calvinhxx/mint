#pragma once

#include "common/api.h"
#include "inference/budget.h"

#include <optional>
#include <span>
#include <string_view>

namespace mint {

struct ModelRate {
    std::string_view name;
    Price price;
    std::string_view alias{};
};

std::span<const ModelRate> builtin_rates(Api api, std::string_view endpoint);
std::optional<Price> builtin_price(Api api, std::string_view model, std::string_view endpoint);

} // namespace mint（命名空间结束）
