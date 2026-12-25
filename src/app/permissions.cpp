#include "permissions.h"
#include "agent/agent_config.h"
#include "cli/cli_options.h"
#include "cli/console.h"
#include "cli/web.h"
#include "providers/user_config.h"
#include "settings/settings.h"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint::app {
namespace {

using Choice = console::ApprovalDecision::Choice;
using console::Approval;

struct Grants {
    bool edits = false;
    std::set<std::string, std::less<>> files;
    std::set<std::string, std::less<>> commands;
    std::set<std::string, std::less<>> local_commands;
    std::set<std::string, std::less<>> jobs;
    std::set<std::string, std::less<>> mcp_tools;
};

const char* permission_mode_name(PermissionMode mode) noexcept {
    switch (mode) {
    case PermissionMode::Ask: return "ask";
    case PermissionMode::AutoEdit: return "auto-edit";
    case PermissionMode::Rules: return "rules";
    case PermissionMode::Yolo: return "yolo";
    }
    return "ask";
}

PermissionMode parse_permission_mode_name(std::string_view mode) {
    if (mode == "ask") return PermissionMode::Ask;
    if (mode == "auto-edit") return PermissionMode::AutoEdit;
    if (mode == "rules") return PermissionMode::Rules;
    if (mode == "yolo") return PermissionMode::Yolo;
    throw std::runtime_error("Expected permission mode ask, auto-edit, rules or yolo.");
}

thread_local ScopedMcpApprover::Approver tls_mcp_approver{};

class PermissionState {
public:
    PermissionState(PermissionRules policy, PermissionMode mode, bool quiet_rules,
                    bool edit_enabled, bool shell_enabled, bool dynamic_allowed)
        : policy_(std::move(policy)),
          allow_edits_(compile_edit_rules_matcher(policy_.allow_edits)),
          deny_edits_(compile_edit_rules_matcher(policy_.deny_edits)),
          mode_(mode), quiet_rules_(quiet_rules),
          edit_enabled_(edit_enabled), shell_enabled_(shell_enabled),
          dynamic_allowed_(dynamic_allowed) {}

    void clear(bool session) {
        const std::lock_guard lock(mutex_);
        turn_ = {};
        if (session) session_ = {};
    }

    void set_prompter(console::ApprovalPrompter prompter) {
        const std::lock_guard lock(mutex_);
        prompter_ = std::move(prompter);
    }

    bool capability_enabled(std::string_view capability) const {
        const std::lock_guard lock(mutex_);
        if (capability == "edit") return edit_enabled_;
        if (capability == "shell") return shell_enabled_;
        throw std::runtime_error("Unknown capability. Expected edit or shell.");
    }

    void set_capability(std::string_view capability, bool enabled) {
        if (!dynamic_allowed_)
            throw std::runtime_error("Runtime permission changes are only allowed in interactive TTY chat.");
        const auto available = Workspace::capabilities();
        if (capability == "edit") {
            if (enabled && !available.edit) throw std::runtime_error("File edits are unavailable in this build.");
            if (enabled) console::enable_approvals();
            const std::lock_guard lock(mutex_);
            edit_enabled_ = enabled;
        } else if (capability == "shell") {
            if (enabled && !available.shell) throw std::runtime_error("Shell commands are unavailable in this build.");
            if (enabled) console::enable_approvals();
            const std::lock_guard lock(mutex_);
            shell_enabled_ = enabled;
        } else {
            throw std::runtime_error("Unknown capability. Expected edit or shell.");
        }
    }

    void set_mode(std::string_view mode_text) {
        if (!dynamic_allowed_)
            throw std::runtime_error("Runtime permission changes are only allowed in interactive TTY chat.");
        const auto next = parse_permission_mode_name(mode_text);
        const std::lock_guard lock(mutex_);
        mode_ = next;
    }

    std::size_t local_grants() const {
        const std::lock_guard lock(mutex_);
        return session_.local_commands.size();
    }

    PermissionSnapshot snapshot(const std::string& sandbox, const WebAccess& web) const {
        const std::lock_guard lock(mutex_);
        const auto scope = [&](bool enabled, bool automatic) {
            if (!enabled) return "off";
            if (mode_ == PermissionMode::Rules) return "rules";
            return automatic ? "auto" : "ask";
        };
        return {permission_mode_name(mode_),
                scope(edit_enabled_, session_.edits || mode_ == PermissionMode::AutoEdit || mode_ == PermissionMode::Yolo),
                scope(shell_enabled_, mode_ == PermissionMode::Yolo),
                sandbox, web.mode_name(), web.can_search(), false,
                session_.files.size(), session_.commands.size(), session_.jobs.size()};
    }

    bool confirm(const EditApproval& request) {
        bool enabled = false;
        PermissionMode mode = PermissionMode::Ask;
        console::ApprovalPrompter prompter;
        {
            const std::lock_guard lock(mutex_);
            enabled = edit_enabled_;
            mode = mode_;
            prompter = prompter_;
        }
        if (!enabled) throw std::runtime_error("File edits disabled. Use /permissions edit on.");
        // Deny rules (exact or glob) always win across every mode.
        // 拒绝规则（精确路径或 glob）在所有模式下均优先。
        if (deny_edits_(request.path, false)) throw std::runtime_error("Blocked by permission deny rule for this file.");
        // Non-exact glob allow rules only apply outside Rules mode so CI rules mode stays strict.
        // 非精确 glob 放行规则仅在非 Rules 模式下生效，确保 CI rules 模式保持严格精确匹配。
        if (allow_edits_(request.path, mode == PermissionMode::Rules)) {
            if (!quiet_rules_) console::print(stderr, "Allowed by file permission rule.\n");
            return true;
        }
        if (mode == PermissionMode::Rules)
            throw std::runtime_error("Blocked by rules mode. No exact allow rule for this file.");
        if (mode == PermissionMode::AutoEdit || mode == PermissionMode::Yolo) return true;
        {
            const std::lock_guard lock(mutex_);
            if (session_.edits || turn_.edits || session_.files.contains(request.path)) return true;
        }
        const auto decision = prompter
            ? prompter(console::Approval::Edit, request.path, request.preview, {})
            : console::confirm_decision(console::Approval::Edit, request.preview,
                                        console::TurnInterrupt::cancelled);
        if (decision.choice == Choice::Deny) {
            if (!decision.reason.empty()) throw std::runtime_error("User declined this change: " + decision.reason);
            return false;
        }
        const std::lock_guard lock(mutex_);
        if (decision.choice == Choice::AllowFile) session_.files.emplace(request.path);
        if (decision.choice == Choice::AllowTurn) turn_.edits = true;
        if (decision.choice == Choice::AllowSession) session_.edits = true;
        return true;
    }

    bool confirm(const CommandApproval& request) {
        bool enabled = false;
        PermissionMode mode = PermissionMode::Ask;
        console::ApprovalPrompter prompter;
        {
            const std::lock_guard lock(mutex_);
            enabled = shell_enabled_;
            mode = mode_;
            prompter = prompter_;
        }
        if (!enabled) throw std::runtime_error("Shell commands disabled. Use /permissions shell on.");
        const auto matches = [&](const auto& rule) { return command_matches_rule(request.command, rule); };
        if (std::ranges::any_of(policy_.deny_commands, matches))
            throw std::runtime_error("Blocked by permission deny rule for this command.");
        if (std::ranges::any_of(policy_.allow_commands, [&](const auto& rule) {
                if (mode == PermissionMode::Rules) return request.command == rule;
                return command_allowed_by_rule(request.command, rule);
            })) {
            if (!quiet_rules_) console::print(stderr, "Allowed by permission rule.\n");
            return true;
        }
        if (mode == PermissionMode::Rules)
            throw std::runtime_error("Blocked by rules mode. No exact allow rule for this command.");
        if (mode == PermissionMode::Yolo) return true;
        // Identical text can have different recipients. Keep local, model and background grants separate.
        // 相同命令的输出接收方可能不同，本地、模型和后台任务的授权互相隔离。
        const auto kind = request.background ? Approval::Job :
                          request.origin == CommandOrigin::Terminal ? Approval::LocalCommand : Approval::Command;
        {
            const std::lock_guard lock(mutex_);
            auto& allowed = kind == Approval::Job ? session_.jobs :
                            kind == Approval::LocalCommand ? session_.local_commands : session_.commands;
            if (allowed.contains(request.command) || (kind == Approval::Command && turn_.commands.contains(request.command)))
                return true;
        }
        const auto decision = prompter
            ? prompter(kind, request.command, request.preview, {})
            : console::confirm_decision(kind, request.preview, console::TurnInterrupt::cancelled);
        if (decision.choice == Choice::Deny) {
            if (!decision.reason.empty()) throw std::runtime_error("User declined this command: " + decision.reason);
            return false;
        }
        const std::lock_guard lock(mutex_);
        auto& allowed = kind == Approval::Job ? session_.jobs :
                        kind == Approval::LocalCommand ? session_.local_commands : session_.commands;
        if (kind == Approval::Command && decision.choice == Choice::AllowTurn) turn_.commands.emplace(request.command);
        if (decision.choice == Choice::AllowSession) allowed.emplace(request.command);
        return true;
    }

    bool confirm_mcp(std::string_view tool, std::string_view preview) {
        PermissionMode mode = PermissionMode::Ask;
        console::ApprovalPrompter prompter;
        {
            const std::lock_guard lock(mutex_);
            mode = mode_;
            prompter = prompter_;
            if (session_.mcp_tools.contains(tool) || turn_.mcp_tools.contains(tool)) return true;
        }
        if (mode == PermissionMode::Rules)
            throw std::runtime_error("Blocked by rules mode. Non-read-only MCP tool requires interactive approval.");
        if (mode == PermissionMode::Yolo) return true;
        const auto decision = prompter
            ? prompter(Approval::Command, tool, preview, {})
            : console::confirm_decision(Approval::Command, preview, console::TurnInterrupt::cancelled);
        if (decision.choice == Choice::Deny) {
            if (!decision.reason.empty()) throw std::runtime_error("User declined MCP tool: " + decision.reason);
            return false;
        }
        const std::lock_guard lock(mutex_);
        if (decision.choice == Choice::AllowTurn) turn_.mcp_tools.emplace(tool);
        if (decision.choice == Choice::AllowSession) session_.mcp_tools.emplace(tool);
        return true;
    }

private:
    PermissionRules policy_;
    EditRuleMatcher allow_edits_;
    EditRuleMatcher deny_edits_;
    PermissionMode mode_;
    bool quiet_rules_;
    bool edit_enabled_;
    bool shell_enabled_;
    bool dynamic_allowed_;
    mutable std::mutex mutex_;
    console::ApprovalPrompter prompter_;
    Grants session_;
    Grants turn_;
};

std::string source(const char* key, bool configured) {
    if (std::getenv(key)) return key;
    return configured ? "config.json" : "default";
}

WebAccess::Mode web_mode(const CliOptions& cli, const UserConfig& defaults) {
    using Mode = WebAccess::Mode;
    if (cli.web) return Mode::On;
    if (!web_fetch_available() || defaults.web_mode == "off") return Mode::Off;
    return defaults.web_mode == "ask" ? Mode::Ask : Mode::Auto;
}

std::string permission_summary(const CliOptions& cli, const Settings& settings,
                               const std::string& sandbox, const std::string& origin,
                               const WebAccess& web, const std::string& web_origin,
                               PermissionMode perm_mode) {
    const auto& rules = settings.permissions;
    const auto project_allow = rules.allow_commands.size() + rules.allow_edits.size() - settings.user_allow_rules;
    const auto project_deny = rules.deny_commands.size() + rules.deny_edits.size() - settings.user_deny_rules;
    const auto counts = [](std::size_t allow, std::size_t deny) {
        return "  allow=" + std::to_string(allow) + "  deny=" + std::to_string(deny) + "\n";
    };
    std::string result = "Launch permissions  ";
    result += cli.editing ? "edit=on" : "edit=off";
    result += cli.shell ? "  shell=on" : "  shell=off";
    result += std::string{"  mode="} + permission_mode_name(perm_mode);
    result += "  " + web.status() + "  (" + web_origin + ")\n";
    if (perm_mode == PermissionMode::Rules)
        result += "Rules  Built-in edits, commands and jobs require exact allow rules. Deny rules take precedence.\n";
    if (web.mode() == WebAccess::Mode::Auto)
        result += "Web  prompt links read automatically, model requests require approval.\n";
    if (web.mode() == WebAccess::Mode::Ask)
        result += "Web  prompt links and model requests require approval.\n";
    result += "Shell sandbox  " + sandbox + "  (" + origin + ")\n";
    result += "User settings.json" + counts(settings.user_allow_rules, settings.user_deny_rules);
    result += "Project settings.json" + counts(project_allow, project_deny);
    result += "Command rules" + counts(rules.allow_commands.size(), rules.deny_commands.size());
    result += "File rules" + counts(rules.allow_edits.size(), rules.deny_edits.size());
    if (settings.project_skipped_privileged)
        result += "Untrusted project: ignored privileged settings.\n";
    return result;
}

} // namespace（匿名命名空间）

ScopedMcpApprover::ScopedMcpApprover(Approver approver) : previous_(std::move(tls_mcp_approver)) {
    tls_mcp_approver = std::move(approver);
}

ScopedMcpApprover::~ScopedMcpApprover() {
    tls_mcp_approver = std::move(previous_);
}

ScopedMcpApprover::Approver ScopedMcpApprover::current() {
    return tls_mcp_approver;
}

SessionPermissions make_permissions(const CliOptions& cli, const UserConfig& defaults, const Settings& settings) {
    SessionPermissions result;
    auto& approvals = result.approvals;
    const auto* env = std::getenv("MINT_SHELL_SANDBOX");
    const auto mode = cli.sandbox.value_or(env ? std::string(env) : defaults.sandbox.value_or("off"));
    const auto caps = Workspace::capabilities();
    const bool supported = caps.shell;
    if (supported) {
        if (mode == "workspace-write") approvals.sandbox = ShellSandbox::WorkspaceWrite;
        else if (mode == "read-only") approvals.sandbox = ShellSandbox::ReadOnly;
        else if (mode != "off") throw std::runtime_error("Expected shell sandbox mode off, workspace-write or read-only.");
    }
    const bool uses_hooks = !cli.hooks.empty() || (!cli.plan_only && !settings.hooks.empty());
    if ((cli.shell || uses_hooks) && approvals.sandbox != ShellSandbox::Off && !Workspace::sandbox_info().available)
        throw std::runtime_error("Requested shell sandbox policy is unavailable on this platform. "
                                 "Use --sandbox off to run unsandboxed.");
    // Enable live capability toggling only in interactive chat sessions, never one-shot/json/serve runs.
    // 仅在交互式会话中启用动态权限切换，单次提问、--json 和 --serve 保持启动时静态权限。
    const bool interactive = cli.action == CliAction::Run && !cli.question.has_value() &&
                             !cli.json && console::is_terminal(stdin) && console::is_terminal(stderr);
    const auto search_limit = budget_env_count("MINT_MAX_WEB_SEARCHES", defaults.max_web_searches.value_or(2),
                                               0, UserConfig::web_search_limit);
    result.web = std::make_shared<WebAccess>(web_mode(cli, defaults), interactive, search_limit);
    approvals.web = result.web->mode() == WebAccess::Mode::On;
    if (result.web->prompt_model())
        approvals.approve_web = [web = result.web](const std::string& url) { return web->approve_model(url); };
    if (const auto* allow = std::getenv("MINT_WEB_ALLOW_LOOPBACK"))
        approvals.web_allow_loopback = std::string_view(allow) == "1";
    const auto perm_mode = cli.approval_mode();
    // --serve handles interactive approvals over JSONL RPC instead of requiring a TTY.
    // --serve 通过 JSONL RPC 处理交互审批，无需绑定终端。
    if (cli.action != CliAction::Serve && cli.needs_approval_prompt()) {
        console::enable_approvals();
    }
    const bool quiet_rules = cli.json || cli.action == CliAction::Serve;
    const auto state = std::make_shared<PermissionState>(
        settings.permissions, perm_mode, quiet_rules, cli.editing, cli.shell, interactive);
    // In interactive TTY chat, always bind approval handlers so capabilities can be toggled live.
    // Non-interactive modes (--json, --serve, pipes) keep static launch-time tool exposure.
    // 在交互式 TTY 会话中始终绑定审批回调以支持动态切换权限；非交互模式保持启动时静态权限。
    if (cli.editing || (interactive && caps.edit))
        approvals.edit = [state](const EditApproval& request) { return state->confirm(request); };
    if (cli.shell || (interactive && caps.shell))
        approvals.command = [state](const CommandApproval& request) { return state->confirm(request); };
    const auto origin = cli.sandbox ? "--sandbox" : source("MINT_SHELL_SANDBOX", defaults.sandbox.has_value());
    const auto web_origin = cli.web ? "--web" : defaults.web_mode ? "config.json" : "default";
    const auto summary = permission_summary(cli, settings, supported ? mode : "unavailable", supported ? origin : "build",
                                            *result.web, web_origin, perm_mode);
    result.snapshot = [state, web = result.web,
                       sandbox = supported ? mode : std::string("unavailable")] {
        return state->snapshot(sandbox, *web);
    };
    result.describe = [snapshot = result.snapshot, state, web = result.web, summary] {
        const auto policy = snapshot();
        auto text = summary + "Session grants  mode=" + policy.mode +
                    "  edits=" + (policy.edit == "auto" ? "all" : policy.edit) + "  shell=" + policy.shell +
                    "  files=" + std::to_string(policy.files) + "  commands=" + std::to_string(policy.commands) +
                    "  jobs=" + std::to_string(policy.jobs) + "  local=" + std::to_string(state->local_grants()) + "\n";
        text += web->can_search() ? "Web search  Exa  max " + std::to_string(web->search_limit()) +
                                    " per turn  granted queries=" + std::to_string(web->search_grants()) + "\n"
                                  : "Web search  disabled\n";
        if (web->grants())
            text += "Approved links  " + std::to_string(web->grants()) + "  (exact URLs, this session)\n";
        return text;
    };
    result.reset = [state, web = result.web] { state->clear(true); web->reset(true); };
    result.end_turn = [state, web = result.web] { state->clear(false); web->reset(false); };
    result.set_approval_prompter = [state](console::ApprovalPrompter p) { state->set_prompter(std::move(p)); };
    result.approve_mcp = [state](std::string_view tool, std::string_view preview) {
        return state->confirm_mcp(tool, preview);
    };
    result.set_capability = [state](std::string_view cap, bool enabled) {
        state->set_capability(cap, enabled);
    };
    result.set_mode = [state](std::string_view mode_text) { state->set_mode(mode_text); };
    result.capability_enabled = [state](std::string_view cap) { return state->capability_enabled(cap); };
    return result;
}

std::string describe_configuration(const CliOptions& cli, const UserConfig& defaults,
                                   const Settings& settings, const AgentConfig& config) {
    const auto loaded = [](bool value) { return value ? "loaded" : "absent"; };
    std::string result = "User config.json  ";
    result += loaded(defaults.loaded);
    result += "\nUser settings.json  ";
    result += loaded(settings.user_loaded);
    result += "\nProject settings.json  ";
    result += loaded(settings.project_loaded);
    result += cli.trust_project ? "  (trusted)\n" : "  (untrusted)\n";
    const auto add = [&](const char* label, std::size_t value, const char* key, bool configured) {
        result += label;
        result += "  " + std::to_string(value) + "  (" + source(key, configured) + ")\n";
    };
    add("Max steps", config.max_steps, "MINT_MAX_STEPS", defaults.max_steps.has_value());
    add("Max calls", config.max_calls, "MINT_MAX_CALLS", defaults.max_calls.has_value());
    add("Parallel reads", config.max_parallel_reads, "MINT_MAX_PARALLEL_READS", defaults.max_parallel_reads.has_value());
    if (config.delegation)
        add("Max subagents", config.max_subagents, "MINT_MAX_SUBAGENTS", defaults.max_subagents.has_value());
    result += "Verification  ";
    result += cli.verify ? "enabled\n" : "disabled\n";
    return result;
}

} // namespace mint::app（命名空间结束）
