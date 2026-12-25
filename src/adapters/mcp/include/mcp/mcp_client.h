#pragma once

#include "tools/tool_registry.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

// Stdio or Streamable HTTP MCP server configuration. Keep nlohmann/json out of this public header.
// 标准输入输出或 Streamable HTTP MCP 服务器配置。公开头文件不暴露 nlohmann/json。
struct McpServerConfig {
    std::string server_name;
    std::vector<std::string> command;
    std::string url;
    std::vector<std::string> headers;
    // Allow exact tool names or {"*"} to register all discovered tools (capped per server).
    // 允许指定精确工具名，或使用 {"*"} 注册全部发现的工具（受单服务数量上限约束）。
    std::vector<std::string> allowed_tools;
    std::chrono::milliseconds timeout{std::chrono::seconds(15)};
    std::size_t max_output_bytes = 16 * 1024;
    // Required before invoking any MCP tool not marked readOnlyHint=true.
    // 调用未标记 readOnlyHint=true 的 MCP 工具前必须通过此审批回调。
    std::function<bool(std::string_view tool, std::string_view preview)> approve_tool{};
};

// Parse an MCP launch command into argv tokens without invoking a shell.
// 将 MCP 启动命令拆分为 argv 参数列表，不经过 Shell 解析。
std::vector<std::string> split_mcp_command(std::string_view command_line);
bool valid_mcp_tool_name(std::string_view name) noexcept;

class McpClient {
public:
    static std::shared_ptr<McpClient> connect(const McpServerConfig& config,
                                              const std::function<bool()>& cancelled = {});
    ~McpClient();
    McpClient(const McpClient&) = delete;
    McpClient& operator=(const McpClient&) = delete;

    // Register allowlisted tools as non-delegatable ReadOnly tools with the "mcp_" prefix.
    // 将白名单工具注册为不可委派的只读工具，并添加 "mcp_" 前缀。
    std::vector<std::string> register_tools(ToolRegistry& registry) const;
    void close() noexcept;

private:
    struct Impl;
    explicit McpClient(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
};

} // namespace mint（命名空间结束）
