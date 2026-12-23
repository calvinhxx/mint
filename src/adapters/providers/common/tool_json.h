#pragma once

#include "core/tool.h"

#include <nlohmann/json_fwd.hpp>

namespace mint {

nlohmann::json tool_schema(const ToolSpec& tool, bool strict);
bool is_strict_json_schema(const nlohmann::json& schema);
ToolArguments decode_arguments(const nlohmann::json& args);

} // namespace mint（命名空间结束）
