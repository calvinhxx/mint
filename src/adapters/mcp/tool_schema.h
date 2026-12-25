#pragma once

#include "core/tool.h"

#include <nlohmann/json_fwd.hpp>

#include <string>

namespace mint::mcp_detail {

ToolSpec translate_tool_spec(const std::string& original_name, const nlohmann::json& tool_json,
                             const std::string& server_name, bool require_read_only_hint = false);

} // namespace mint::mcp_detail（命名空间结束）
