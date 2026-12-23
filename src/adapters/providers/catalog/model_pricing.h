#pragma once

#include "common/api.h"
#include "inference/budget.h"

#include <optional>
#include <string_view>

namespace mint {

std::optional<Price> builtin_price(Api api, std::string_view model, std::string_view endpoint);

} // namespace mint（命名空间结束）
