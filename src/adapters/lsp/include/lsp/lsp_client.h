#pragma once

#include "tools/tool_registry.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

// Read-only stdio LSP client configuration. Keep nlohmann/json out of this public header.
// 只读标准输入输出 LSP 客户端配置。公开头文件不暴露 nlohmann/json。
struct LspServerConfig {
    std::filesystem::path workspace_root;
    std::vector<std::string> command;
    std::vector<std::string> extensions;
    std::chrono::milliseconds timeout{std::chrono::seconds(15)};
    std::size_t max_output_bytes = 16 * 1024;
};

std::vector<std::string> split_lsp_command(std::string_view command_line);
std::string path_to_file_uri(const std::filesystem::path& absolute_path);
std::optional<std::string> uri_to_workspace_relative(std::string_view uri,
                                                     const std::filesystem::path& workspace_root);

class LspClient {
public:
    static std::shared_ptr<LspClient> connect(const LspServerConfig& config,
                                              const std::function<bool()>& cancelled = {});
    ~LspClient();
    LspClient(const LspClient&) = delete;
    LspClient& operator=(const LspClient&) = delete;

    // Register read-only LSP navigation tools (non-delegatable, prefix "lsp_").
    // 注册只读 LSP 导航工具（不可委派，前缀为 "lsp_"）。
    bool handles_path(std::string_view relative_path) const noexcept;
    // Sync the latest file content to the LSP server and return formatted diagnostics if any.
    // 将最新文件内容同步至 LSP 服务端，若有诊断信息则返回格式化文本。
    std::string sync_and_diagnose(const std::string& relative_path,
                                  const std::function<bool()>& cancelled = {});
    std::vector<std::string> register_tools(ToolRegistry& registry) const;
    static std::vector<std::string> register_routed_tools(ToolRegistry& registry,
                                                          std::vector<std::shared_ptr<LspClient>> clients);
    void close() noexcept;

private:
    struct Impl;
    static std::vector<std::string> bind_tools(ToolRegistry&, std::vector<std::weak_ptr<Impl>>);
    explicit LspClient(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
};

} // namespace mint（命名空间结束）
