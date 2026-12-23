#include "http_result.h"
#include "core/text.h"
#include "transport/event_stream.h"
#include "transport/http.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <stdexcept>
#include <string_view>

namespace mint::mcp_detail {
using Json = nlohmann::json;

Json unwrap_response(const Json& response, std::int64_t id) {
    if (!response.contains("id") || response["id"].is_null()) return Json(nullptr);
    if (!response["id"].is_number_integer() && !response["id"].is_number_unsigned()) return Json(nullptr);
    if (response["id"].get<std::int64_t>() != id) return Json(nullptr);
    if (const auto err_it = response.find("error"); err_it != response.end() && err_it->is_object()) {
        const auto msg = err_it->contains("message") && err_it->at("message").is_string()
                             ? clean_output(err_it->at("message").get_ref<const std::string&>())
                             : std::string("MCP RPC error.");
        throw std::runtime_error(msg);
    }
    const auto res_it = response.find("result");
    if (res_it == response.end())
        throw std::runtime_error("MCP server response is missing 'result'.");
    return *res_it;
}

Json http_result(const HttpResponse& reply, std::int64_t id) {
    if (reply.status < 200 || reply.status >= 300)
        throw std::runtime_error("MCP HTTP server returned HTTP " + std::to_string(reply.status) + ".");
    if (reply.content_type == "text/event-stream") {
        std::optional<Json> matched;
        std::optional<Json> error_reply;
        EventStream parser([&](std::string_view data) {
            if (data.empty() || data == "[DONE]" || matched || error_reply) return;
            const auto parsed = Json::parse(data, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object()) return;
            if (!parsed.contains("id") || parsed["id"].is_null()) return;
            if (!parsed["id"].is_number_integer() && !parsed["id"].is_number_unsigned()) return;
            if (parsed["id"].get<std::int64_t>() != id) return;
            if (parsed.contains("error")) error_reply = parsed;
            else matched = parsed;
        });
        parser.feed(reply.body);
        parser.feed("\n\n");
        if (error_reply) return unwrap_response(*error_reply, id);
        if (!matched) throw std::runtime_error("MCP HTTP SSE stream ended without matching response.");
        return unwrap_response(*matched, id);
    }
    const auto response = Json::parse(reply.body, nullptr, false);
    if (response.is_discarded() || !response.is_object())
        throw std::runtime_error("MCP HTTP server returned invalid JSON-RPC data.");
    if (!response.contains("id") || response["id"].is_null() ||
        (!response["id"].is_number_integer() && !response["id"].is_number_unsigned()) ||
        response["id"].get<std::int64_t>() != id) {
        throw std::runtime_error("MCP HTTP server returned mismatched JSON-RPC id.");
    }
    return unwrap_response(response, id);
}

} // namespace mint::mcp_detail（命名空间结束）
