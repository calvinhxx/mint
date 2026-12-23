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

namespace mint::app {
namespace {

using Choice = console::ApprovalDecision::Choice;

struct Grants {
    bool edits = false;
    std::set<std::string, std::less<>> files;
    std::set<std::string, std::less<>> commands;
    std::set<std::string, std::less<>> jobs;
};

enum class PermissionMode { Ask, AutoEdit, Yolo };

const char* permission_mode_name(PermissionMode mode) noexcept {
    switch (mode) {
    case PermissionMode::Ask: return "ask";
    case PermissionMode::AutoEdit: return "auto-edit";
    case PermissionMode::Yolo: return "yolo";
    }
    return "ask";
}

PermissionMode parse_permission_mode(const std::optional<std::string>& value) {
    if (!value || *value == "ask") return PermissionMode::Ask;
    if (*value == "auto-edit") return PermissionMode::AutoEdit;
    if (*value == "yolo") return PermissionMode::Yolo;
    throw std::runtime_error("Expected --permission-mode ask, auto-edit or yolo.");
}

class PermissionState {
public:
    PermissionState(PermissionRules policy, PermissionMode mode, bool quiet_rules)
        : policy_(std::move(policy)), mode_(mode), quiet_rules_(quiet_rules) {}

    void clear(bool session) {
        const std::lock_guard lock(mutex_);
        turn_ = {};
        if (session) session_ = {};
    }

    void set_prompter(console::ApprovalPrompter prompter) {
        const std::lock_guard lock(mutex_);
        prompter_ = std::move(prompter);
    }

    PermissionSnapshot snapshot(bool edit, bool shell, const std::string& sandbox, const WebAccess& web) const {
        const std::lock_guard lock(mutex_);
        return {permission_mode_name(mode_),
                !edit ? "off" : session_.edits || mode_ != PermissionMode::Ask ? "auto" : "ask",
                !shell ? "off" : mode_ == PermissionMode::Yolo ? "auto" : "ask",
                sandbox, web.mode_name(), web.can_search(), false,
                session_.files.size(), session_.commands.size(), session_.jobs.size()};
    }

    bool confirm(const EditApproval& request) {
        const auto matches = [&](const auto& paths) { return std::ranges::find(paths, request.path) != paths.end(); };
        if (matches(policy_.deny_edits)) throw std::runtime_error("Blocked by permission deny rule for this file.");
        if (matches(policy_.allow_edits)) {
            if (!quiet_rules_) console::print(stderr, "Allowed by file permission rule.\n");
            return true;
        }
        // auto-edit and yolo skip interactive prompts while preserving deny rules above.
        // auto-edit 和 yolo 跳过交互确认，但始终保留上方的拒绝规则。
        if (mode_ != PermissionMode::Ask) return true;
        console::ApprovalPrompter prompter;
        {
            const std::lock_guard lock(mutex_);
            if (session_.edits || turn_.edits || session_.files.contains(request.path)) return true;
            prompter = prompter_;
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
        const auto matches = [&](const auto& rule) { return command_matches_rule(request.command, rule); };
        if (std::ranges::any_of(policy_.deny_commands, matches))
            throw std::runtime_error("Blocked by permission deny rule for this command.");
        if (std::ranges::any_of(policy_.allow_commands, [&](const auto& rule) {
                return command_allowed_by_rule(request.command, rule);
            })) {
            if (!quiet_rules_) console::print(stderr, "Allowed by permission rule.\n");
            return true;
        }
        if (mode_ == PermissionMode::Yolo) return true;
        // A foreground approval cannot authorize a background job with the same text.
        // 即使命令文本相同，前台审批也不能授权后台任务。
        auto& allowed = request.background ? session_.jobs : session_.commands;
        console::ApprovalPrompter prompter;
        {
            const std::lock_guard lock(mutex_);
            if (allowed.contains(request.command) || (!request.background && turn_.commands.contains(request.command)))
                return true;
            prompter = prompter_;
        }
        const auto kind = request.background ? console::Approval::Job : console::Approval::Command;
        const auto decision = prompter
            ? prompter(kind, request.command, request.preview, {})
            : console::confirm_decision(kind, request.preview, console::TurnInterrupt::cancelled);
        if (decision.choice == Choice::Deny) {
            if (!decision.reason.empty()) throw std::runtime_error("User declined this command: " + decision.reason);
            return false;
        }
        const std::lock_guard lock(mutex_);
        if (decision.choice == Choice::AllowTurn) turn_.commands.emplace(request.command);
        if (decision.choice == Choice::AllowSession) allowed.emplace(request.command);
        return true;
    }

private:
    PermissionRules policy_;
    PermissionMode mode_;
    bool quiet_rules_;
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

SessionPermissions make_permissions(const CliOptions& cli, const UserConfig& defaults, const Settings& settings) {
    SessionPermissions result;
    auto& approvals = result.approvals;
    const auto* env = std::getenv("MINT_SHELL_SANDBOX");
    const auto mode = cli.sandbox.value_or(env ? std::string(env) : defaults.sandbox.value_or("off"));
    const bool supported = Workspace::capabilities().shell;
    if (supported) {
        if (mode == "workspace-write") approvals.sandbox = ShellSandbox::WorkspaceWrite;
        else if (mode == "read-only") approvals.sandbox = ShellSandbox::ReadOnly;
        else if (mode != "off") throw std::runtime_error("Expected shell sandbox mode off, workspace-write or read-only.");
    }
    if (cli.shell && approvals.sandbox != ShellSandbox::Off && !Workspace::sandbox_info().available)
        throw std::runtime_error("Requested shell sandbox policy is unavailable on this platform. "
                                 "Use --sandbox off to run unsandboxed.");
    const bool interactive = !cli.json && cli.action != CliAction::Serve &&
                             console::is_terminal(stdin) && console::is_terminal(stderr);
    const auto search_limit = budget_env_count("MINT_MAX_WEB_SEARCHES", defaults.max_web_searches.value_or(2),
                                               0, UserConfig::web_search_limit);
    result.web = std::make_shared<WebAccess>(web_mode(cli, defaults), interactive, search_limit);
    approvals.web = result.web->mode() == WebAccess::Mode::On;
    if (result.web->prompt_model())
        approvals.approve_web = [web = result.web](const std::string& url) { return web->approve_model(url); };
    if (const auto* allow = std::getenv("MINT_WEB_ALLOW_LOOPBACK"))
        approvals.web_allow_loopback = std::string_view(allow) == "1";
    const auto perm_mode = parse_permission_mode(cli.permission_mode);
    // --serve handles interactive approvals over JSONL RPC instead of requiring a TTY.
    // --serve 通过 JSONL RPC 处理交互审批，无需绑定终端。
    if (cli.action != CliAction::Serve &&
        ((cli.editing && perm_mode == PermissionMode::Ask) ||
         (cli.shell && perm_mode != PermissionMode::Yolo))) {
        console::enable_approvals();
    }
    const bool quiet_rules = cli.json || cli.action == CliAction::Serve;
    const auto state = std::make_shared<PermissionState>(settings.permissions, perm_mode, quiet_rules);
    if (cli.editing) approvals.edit = [state](const EditApproval& request) { return state->confirm(request); };
    if (cli.shell) approvals.command = [state](const CommandApproval& request) { return state->confirm(request); };
    const auto origin = cli.sandbox ? "--sandbox" : source("MINT_SHELL_SANDBOX", defaults.sandbox.has_value());
    const auto web_origin = cli.web ? "--web" : defaults.web_mode ? "config.json" : "default";
    const auto summary = permission_summary(cli, settings, supported ? mode : "unavailable", supported ? origin : "build",
                                            *result.web, web_origin, perm_mode);
    result.snapshot = [state, web = result.web, edit = cli.editing, shell = cli.shell,
                       sandbox = supported ? mode : std::string("unavailable")] {
        return state->snapshot(edit, shell, sandbox, *web);
    };
    result.describe = [snapshot = result.snapshot, web = result.web, summary] {
        const auto policy = snapshot();
        auto text = summary + "Session grants  mode=" + policy.mode +
                    "  edits=" + (policy.edit == "auto" ? "all" : policy.edit) + "  shell=" + policy.shell +
                    "  files=" + std::to_string(policy.files) + "  commands=" + std::to_string(policy.commands) +
                    "  jobs=" + std::to_string(policy.jobs) + "\n";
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
