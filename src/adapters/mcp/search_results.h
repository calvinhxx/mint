#pragma once

#include <nlohmann/json_fwd.hpp>

#include <string>

namespace mint::mcp_detail {

std::string format_search_results(const nlohmann::json& result);

} // namespace mint::mcp_detail（命名空间结束）
