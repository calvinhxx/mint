#pragma once

#include "stdio/process.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

enum class StdioFraming { Line, ContentLength };

std::size_t parse_content_length(std::string_view headers, std::size_t max_bytes);

// Shared stdio RPC transport supporting line-delimited (MCP) and Content-Length (LSP) framing.
// 共享的标准输入输出 RPC 传输层，支持按行分帧（MCP）与 Content-Length 分帧（LSP）。
class StdioRpcTransport {
public:
    StdioRpcTransport(const std::vector<std::string>& argv, std::string_view label,
                      StdioFraming framing, std::initializer_list<const char*> extra_env = {});

    // Unsolicited notifications and replies to server requests share the original request deadline.
    // 主动通知及服务端请求的应答均沿用本次请求的截止时间。
    std::chrono::milliseconds remaining(StdioProcess::Clock::time_point deadline) const;
    void write_frame(std::string_view payload, std::chrono::milliseconds timeout,
                     const std::function<bool()>& cancelled = {});
    std::string read_frame(std::chrono::milliseconds timeout, std::size_t max_bytes,
                           const std::function<bool()>& cancelled = {});
    std::optional<std::string> try_read_frame(std::chrono::milliseconds timeout, std::size_t max_bytes,
                                              const std::function<bool()>& cancelled = {});
    void close() noexcept {
        process_.close();
        pending_.clear();
        pending_offset_ = 0;
    }

private:
    void consume_pending(std::size_t count) noexcept;
    std::string read_line(std::chrono::milliseconds timeout, std::size_t max_bytes,
                          const std::function<bool()>& cancelled);
    std::string read_content_length(std::chrono::milliseconds timeout, std::size_t max_bytes,
                                    const std::function<bool()>& cancelled);

    StdioProcess process_;
    std::string label_;
    StdioFraming framing_;
    std::string pending_;
    std::size_t pending_offset_ = 0;
};

} // namespace mint（命名空间结束）
