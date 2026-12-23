#pragma once

#include "common/api.h"
#include "inference/model_catalog.h"

#include <nlohmann/json_fwd.hpp>
#include <string_view>

namespace mint {

std::string_view openai_snapshot_base(std::string_view id);
ModelCapabilities model_capabilities(Api api, std::string_view base, std::string_view id,
                                     const nlohmann::json* metadata = nullptr);

} // namespace mint（命名空间结束）
