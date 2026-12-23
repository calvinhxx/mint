#pragma once

#include "inference/budget.h"

#include <nlohmann/json_fwd.hpp>

#include <optional>

namespace mint {

// Unsupported or malformed public rates never authorize a free request.
// 不支持或格式错误的公开费率不能授权免费请求。
std::optional<Price> models_dev_price(const nlohmann::json& cost);

} // namespace mint（命名空间结束）
