#pragma once

#include "tools/tool_registry.h"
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
};

bool web_fetch_available() noexcept;
std::string web_read_target(const std::string& url, const std::string& github_repo, bool allow_loopback = false);
// A nonempty owner/name must match the approved canonical GitHub root URL.
// 非空的 owner/name 必须与获准读取的 GitHub 仓库规范根网址匹配。
std::string fetch_web_context(const std::string& url, const std::string& github_repo,
                              const std::function<bool()>& cancelled, bool allow_loopback = false);
std::string workspace_instructions(const WorkspaceApprovals& approvals = {});
ToolRegistry workspace_tools(const Workspace& workspace, const WorkspaceApprovals& approvals = {});

} // namespace mint（命名空间结束）
