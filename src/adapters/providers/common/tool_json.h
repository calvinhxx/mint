#pragma once

#include "core/tool.h"

#include <nlohmann/json_fwd.hpp>

#include <string>
#include <string_view>

namespace mint {

nlohmann::json tool_schema(const ToolSpec& tool, bool strict);
bool is_strict_json_schema(const nlohmann::json& schema);
ToolArguments decode_arguments(const nlohmann::json& args);
// Treat empty or whitespace-only tool arguments as {}; fail closed on malformed non-empty JSON.
// 将空或纯空白工具参数视为 {}；非空格式错误的 JSON 按失败关闭策略抛错拒绝。
ToolCall decode_tool_call(std::string id, std::string name, std::string_view raw_json_arguments);

} // namespace mint（命名空间结束）
