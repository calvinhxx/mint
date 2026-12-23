#pragma once

#include "mcp/mcp_client.h"
#include "stdio/rpc_transport.h"
#include "transport/http.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <mutex>
#include <optional>

namespace mint::mcp_detail {

void validate_http_headers(const McpServerConfig& config);

// Keep request IDs, transport state and header handling inside one serialized connection.
// 请求编号、传输状态与请求头处理均归属于串行访问的连接。
class Channel {
    using Json = nlohmann::json;
    using Stop = std::function<bool()>;

public:
    explicit Channel(const McpServerConfig& config);
    Json request(std::string_view method, const Json& params, const Stop& cancelled);
    void notify(std::string_view method, const Json& params, const Stop& cancelled);
    std::string call(const std::string& name, const ToolArguments& args, const Stop& cancelled);
    void close() noexcept;

private:
    HttpResponse post(const Json& message, const Stop& cancelled);

    const McpServerConfig config;
    std::mutex mutex;
    std::optional<StdioRpcTransport> stdio_transport;
    std::optional<HttpClient> http_client;
    std::string mcp_session_id;
    std::int64_t next_id = 1;
    bool closed = false;
};

} // namespace mint::mcp_detail（命名空间结束）
