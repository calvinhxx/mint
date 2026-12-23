#include "channel.h"
#include "core/text.h"
#include "http_result.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace mint::mcp_detail {
namespace {

using Json = nlohmann::json;
constexpr std::size_t max_rpc_line_bytes = 256 * 1024;
constexpr std::size_t max_notifications_skipped = 64;
constexpr std::size_t max_http_headers = 16;
constexpr std::size_t max_http_header_bytes = 2048;

std::string lower_ascii(std::string_view input) {
    std::string out(input);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return out;
}

bool valid_header_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128) return false;
    for (const char ch : name) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
        if (!ok) return false;
    }
    return true;
}

bool is_reserved_transport_header(std::string_view lower_name) noexcept {
    return lower_name == "host" || lower_name == "content-length" || lower_name == "content-type" ||
           lower_name == "accept" || lower_name == "mcp-session-id" ||
           lower_name == "transfer-encoding" || lower_name == "connection";
}

Json tool_value_to_json(const ToolValue& value) {
    if (const auto* s = std::get_if<std::string>(&value)) return *s;
    if (const auto* i = std::get_if<std::int64_t>(&value)) return *i;
    if (const auto* d = std::get_if<double>(&value)) return *d;
    if (const auto* b = std::get_if<bool>(&value)) return *b;
    if (std::holds_alternative<std::nullptr_t>(value)) return nullptr;
    if (const auto* arr = std::get_if<ToolBox<ToolArray>>(&value)) {
        Json out = Json::array();
        if (arr->get()) {
            for (const auto& item : (*arr)->items) out.push_back(tool_value_to_json(item));
        }
        return out;
    }
    if (const auto* obj = std::get_if<ToolBox<ToolObject>>(&value)) {
        Json out = Json::object();
        if (obj->get()) {
            for (const auto& [k, v] : (*obj)->fields) out[k] = tool_value_to_json(v);
        }
        return out;
    }
    return nullptr;
}

Json tool_args_to_json(const ToolArguments& args) {
    Json out = Json::object();
    for (const auto& [name, value] : args) out[name] = tool_value_to_json(value);
    return out;
}

std::string extract_tool_output(const Json& result, std::size_t max_bytes) {
    const bool is_error = result.contains("isError") && result["isError"].is_boolean() && result["isError"].get<bool>();
    std::string combined;
    if (const auto content_it = result.find("content"); content_it != result.end() && content_it->is_array()) {
        for (const auto& block : *content_it) {
            if (block.is_object() && block.contains("type") && block["type"] == "text" &&
                block.contains("text") && block["text"].is_string()) {
                if (!combined.empty()) combined.push_back('\n');
                combined += block["text"].get_ref<const std::string&>();
            }
        }
        if (combined.empty() && !content_it->empty()) combined = content_it->dump();
    } else if (const auto struct_it = result.find("structuredContent"); struct_it != result.end()) {
        combined = struct_it->dump();
    } else {
        combined = result.dump();
    }
    auto cleaned = clean_output(combined);
    cleaned = truncate_utf8(cleaned, max_bytes, "\n[output truncated]");
    if (is_error)
        throw std::runtime_error(cleaned.empty() ? "MCP tool reported an error." : cleaned);
    return cleaned;
}

} // namespace（匿名命名空间）

void validate_http_headers(const McpServerConfig& config) {
    if (config.headers.empty()) return;
    if (config.url.empty())
        throw std::runtime_error("MCP HTTP headers require url.");
    if (config.headers.size() > max_http_headers)
        throw std::runtime_error("MCP server supports at most 16 HTTP headers.");
    for (const auto& header : config.headers) {
        if (header.empty() || header.size() > max_http_header_bytes ||
            header.find_first_of("\r\n\0", 0, 3) != header.npos)
            throw std::runtime_error("Invalid MCP HTTP header.");
        const auto colon = header.find(':');
        if (colon == header.npos || colon == 0)
            throw std::runtime_error("Invalid MCP HTTP header format.");
        const auto name = std::string_view(header).substr(0, colon);
        if (!valid_header_name(name))
            throw std::runtime_error("Invalid MCP HTTP header name.");
        if (is_reserved_transport_header(lower_ascii(name)))
            throw std::runtime_error("MCP HTTP header overrides a reserved transport header.");
    }
}

Channel::Channel(const McpServerConfig& cfg) : config(cfg) {
    if (!config.url.empty()) http_client.emplace();
    else stdio_transport.emplace(config.command, "MCP", StdioFraming::Line);
}

HttpResponse Channel::post(const Json& message, const Stop& cancelled) {
    auto headers = config.headers;
    if (!mcp_session_id.empty()) headers.push_back("Mcp-Session-Id: " + mcp_session_id);
    auto reply = http_client->post_mcp(config.url, headers, message.dump(), config.timeout, cancelled);
    if (!reply.mcp_session_id.empty()) mcp_session_id = reply.mcp_session_id;
    return reply;
}

Json Channel::request(std::string_view method, const Json& params, const std::function<bool()>& cancelled) {
    const std::lock_guard lock(mutex);
    if (closed) throw std::runtime_error("MCP server connection is closed.");
    const auto id = next_id++;
    const Json message{
        {"jsonrpc", "2.0"},
        {"id", id},
        {"method", method},
        {"params", params},
    };
    if (http_client) return http_result(post(message, cancelled), id);
    stdio_transport->write_frame(message.dump(), config.timeout, cancelled);
    for (std::size_t skipped = 0; skipped <= max_notifications_skipped; ++skipped) {
        const auto raw = stdio_transport->read_frame(config.timeout, max_rpc_line_bytes, cancelled);
        const auto response = Json::parse(raw, nullptr, false);
        if (response.is_discarded() || !response.is_object())
            throw std::runtime_error("MCP server returned invalid JSON-RPC data.");
        // Answer server-initiated requests (such as ping) to avoid deadlocks.
        // 响应服务端主动发起的请求（如 ping），避免双方死锁。
        if (response.contains("method") && response["method"].is_string() &&
            response.contains("id") && !response["id"].is_null()) {
            const Json reply = response["method"] == "ping"
                                   ? Json{{"jsonrpc", "2.0"}, {"id", response["id"]}, {"result", Json::object()}}
                                   : Json{{"jsonrpc", "2.0"}, {"id", response["id"]},
                                          {"error", {{"code", -32601}, {"message", "Method not supported"}}}};
            stdio_transport->write_frame(reply.dump(), config.timeout, cancelled);
            continue;
        }
        if (!response.contains("id") || response["id"].is_null()) continue;
        if (!response["id"].is_number_integer() && !response["id"].is_number_unsigned()) continue;
        if (response["id"].get<std::int64_t>() != id) continue;
        return unwrap_response(response, id);
    }
    throw std::runtime_error("MCP server emitted too many unsolicited notifications.");
}

void Channel::notify(std::string_view method, const Json& params, const std::function<bool()>& cancelled) {
    const std::lock_guard lock(mutex);
    if (closed) return;
    const Json message{
        {"jsonrpc", "2.0"},
        {"method", method},
        {"params", params},
    };
    if (http_client) {
        const auto reply = post(message, cancelled);
        if (reply.status < 200 || reply.status >= 300)
            throw std::runtime_error("MCP HTTP notification failed (HTTP " + std::to_string(reply.status) + ").");
        return;
    }
    stdio_transport->write_frame(message.dump(), config.timeout, cancelled);
}

void Channel::close() noexcept {
    const std::lock_guard lock(mutex);
    if (!closed) {
        closed = true;
        if (stdio_transport) stdio_transport->close();
        http_client.reset();
    }
}

std::string Channel::call(const std::string& name, const ToolArguments& args, const Stop& cancelled) {
    const auto result = request("tools/call", {{"name", name}, {"arguments", tool_args_to_json(args)}}, cancelled);
    return extract_tool_output(result, config.max_output_bytes);
}

} // namespace mint::mcp_detail（命名空间结束）
