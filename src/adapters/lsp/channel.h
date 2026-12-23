#pragma once

#include "stdio/rpc_transport.h"

#include <nlohmann/json_fwd.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>

namespace mint::lsp_detail {

// The owning LSP client serializes requests. Notifications always run on its calling thread.
// LSP 客户端串行发送请求，通知始终由同一调用线程处理。
class Channel {
    using Json = nlohmann::json;
    using Timeout = std::chrono::milliseconds;
    using Stop = std::function<bool()>;
    using Publish = std::function<void(const Json&)>;

public:
    Channel(const std::vector<std::string>& argv, Publish publish);
    Json request(std::string_view method, const Json& params, Timeout timeout, const Stop& cancelled);
    void notify(std::string_view method, const Json& params, Timeout timeout, const Stop& cancelled);
    bool receive(Timeout wait, const Stop& cancelled);
    bool closed() const noexcept { return closed_; }
    void close(bool initialized) noexcept;

private:
    bool handle_message(const Json& msg, Timeout timeout, const Stop& cancelled);
    void reply_server_request(const Json& msg, Timeout timeout, const Stop& cancelled);

    StdioRpcTransport transport;
    Publish publish_;
    std::int64_t next_id = 1;
    bool closed_ = false;
};

} // namespace mint::lsp_detail（命名空间结束）
