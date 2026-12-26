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
struct ResolvedConfig;
struct Settings;
class WebAccess;
}

namespace mint::app {

struct SessionPermissions {
    WorkspaceApprovals approvals;
    std::shared_ptr<WebAccess> web;
    std::function<std::string()> describe;
    std::function<PermissionSnapshot()> snapshot;
    std::function<void()> reset;
    std::function<void()> end_turn;
    std::function<void(console::ApprovalPrompter)> set_approval_prompter;
    std::function<void(std::string_view capability, bool enabled)> set_capability;
    std::function<void(std::string_view mode)> set_mode;
    std::function<bool(std::string_view capability)> capability_enabled;
};

SessionPermissions make_permissions(const CliOptions& cli, const ResolvedConfig& resolved,
                                    const Settings& settings);

} // namespace mint::app（命名空间结束）
