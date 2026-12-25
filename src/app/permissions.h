#pragma once

#include "cli/console.h"
#include "cli/host.h"
#include "workspace_tools/workspace_tools.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace mint {
struct CliOptions;
struct Settings;
struct UserConfig;
struct AgentConfig;
class WebAccess;
}

namespace mint::app {

// RAII scope passing PermissionState's MCP approver into connect_tools without widening tools.h.
// RAII 作用域守卫：将 PermissionState 的 MCP 审批器传给 connect_tools，无需修改 tools.h 签名。
class ScopedMcpApprover {
public:
    using Approver = std::function<bool(std::string_view tool, std::string_view preview)>;
    explicit ScopedMcpApprover(Approver approver);
    ~ScopedMcpApprover();
    ScopedMcpApprover(const ScopedMcpApprover&) = delete;
    ScopedMcpApprover& operator=(const ScopedMcpApprover&) = delete;
    static Approver current();

private:
    Approver previous_;
};

struct SessionPermissions {
    WorkspaceApprovals approvals;
    std::shared_ptr<WebAccess> web;
    std::function<std::string()> describe;
    std::function<PermissionSnapshot()> snapshot;
    std::function<void()> reset;
    std::function<void()> end_turn;
    std::function<void(console::ApprovalPrompter)> set_approval_prompter;
    std::function<bool(std::string_view tool, std::string_view preview)> approve_mcp;
    std::function<void(std::string_view capability, bool enabled)> set_capability;
    std::function<void(std::string_view mode)> set_mode;
    std::function<bool(std::string_view capability)> capability_enabled;
};

SessionPermissions make_permissions(const CliOptions& cli, const UserConfig& defaults, const Settings& settings);
std::string describe_configuration(const CliOptions& cli, const UserConfig& defaults,
                                   const Settings& settings, const AgentConfig& config);

} // namespace mint::app（命名空间结束）
