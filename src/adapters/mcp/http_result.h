#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>

namespace mint {
struct HttpResponse;

namespace mcp_detail {
nlohmann::json unwrap_response(const nlohmann::json& response, std::int64_t id);
nlohmann::json http_result(const HttpResponse& reply, std::int64_t id);
} // namespace mcp_detail（命名空间结束）
} // namespace mint（命名空间结束）
