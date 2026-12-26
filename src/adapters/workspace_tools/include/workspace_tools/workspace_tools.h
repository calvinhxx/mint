#pragma once

#include "tools/tool_registry.h"
#include "tools/worker_edits.h"
#include "workspace/workspace.h"

#include <functional>
#include <string>
#include <string_view>

namespace mint {

struct WorkspaceApprovals {
    using AfterEdit = std::function<std::string(std::string_view relative_path, const std::function<bool()>& cancelled)>;
    ApproveEdit edit;
    ApproveCommand command;
    ShellSandbox sandbox = ShellSandbox::Off;
    bool web = false;
    bool web_allow_loopback = false;
    // An interactive decision runs only on the main tool dispatch thread.
    // 交互式审批只在主工具调度线程执行。
    std::function<bool(const std::string&)> approve_web{};
    // Optional post-edit hook (e.g., LSP sync + diagnostics) appended after edit_file/create_file.
    // 可选的编辑后钩子（如 LSP 同步与诊断），输出附加在 edit_file/create_file 结果之后。
    AfterEdit after_edit{};
    // Optional live output callback invoked with stdout/stderr chunks during run_command.
    // 可选的实时输出回调，在 run_command 执行期间接收 stdout/stderr 分块数据。
    std::function<void(std::string_view)> on_command_output{};
    // Optional approval callback for non-read-only MCP tools.
    // 可选的非只读 MCP 工具审批回调。
    std::function<bool(std::string_view tool, std::string_view preview)> approve_mcp{};
};

// Launch each connection once with bounded concurrency. The caller registers the results in order.
// 限制并发数，每个连接仅初始化一次。调用方按原有顺序注册结果。
using ServerInitializer = std::function<void(std::size_t, const std::function<bool()>&)>;
void initialize_tool_servers(std::size_t count, const std::function<bool()>& cancelled,
                             const ServerInitializer& connect);

bool web_fetch_available() noexcept;
std::string web_read_target(const std::string& url, const std::string& github_repo, bool allow_loopback = false);
// A nonempty owner/name must match the approved canonical GitHub root URL.
// 非空的 owner/name 必须与获准读取的 GitHub 仓库规范根网址匹配。
std::string fetch_web_context(const std::string& url, const std::string& github_repo,
                              const std::function<bool()>& cancelled, bool allow_loopback = false);
std::string workspace_instructions(const WorkspaceApprovals& approvals = {});
ToolRegistry workspace_tools(const Workspace& workspace, const WorkspaceApprovals& approvals = {});
WorkerEditFactory worker_edits(const Workspace& workspace, const ApproveEdit& approve);

} // namespace mint（命名空间结束）
