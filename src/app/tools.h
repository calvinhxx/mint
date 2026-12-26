#pragma once

#include "agent/agent_config.h"
#include "workspace_tools/workspace_tools.h"

#include <filesystem>
#include <memory>
#include <vector>

namespace mint {
struct CliOptions;
class LspClient;
class McpClient;
struct ResolvedConfig;
class WebAccess;
struct Settings;
}

namespace mint::app {

// The registry holds weak client handles. Keep the owners alive until the runtime has stopped.
// 工具注册表持有客户端弱引用，所有者必须保留到运行时结束。
struct ToolSet {
    std::vector<std::shared_ptr<McpClient>> mcp_clients;
    std::vector<std::shared_ptr<LspClient>> lsp_clients;
    std::string mcp_summary;
    std::string lsp_summary;
    ToolRegistry registry;
};

AgentConfig agent_config(const CliOptions& cli, const ResolvedConfig& resolved,
                         const WorkspaceApprovals& approvals);
ToolSet connect_tools(const Workspace& workspace, const WorkspaceApprovals& approvals,
                      const std::shared_ptr<WebAccess>& web,
                      const CliOptions& cli, const Settings& settings,
                      const ResolvedConfig& resolved,
                      const std::filesystem::path& root);

} // namespace mint::app（命名空间结束）
