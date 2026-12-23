#pragma once

#include "common/api.h"
#include "inference/model_catalog.h"

#include <nlohmann/json_fwd.hpp>

namespace mint {

void read_reasoning_capabilities(ModelCapabilities& caps, Api api, const nlohmann::json& metadata);
ReasoningProfile reasoning_profile(Api api, std::string_view id, const ModelCapabilities& caps);

} // namespace mint（命名空间结束）
