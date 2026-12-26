#include "workspace_host.h"
#include "agent/agent.h"
#include "cli/prompt_urls.h"
#include "cli/cli_options.h"
#include "cli/console.h"
#include "cli/json_events.h"
#include "settings/settings.h"
#include "providers/user_config.h"
#include "session/model_preferences.h"
#include "session/prompt_history.h"
#include "session/session_store.h"
#include "workspace/agents.h"
#include "workspace/attachments.h"
#include "workspace/custom_commands.h"
#include "workspace/skills.h"
#include "workspace/workspace.h"
#include "workspace_tools/workspace_tools.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>

namespace mint::app {
namespace {

std::string list_jobs(const Workspace& workspace) {
    const auto jobs = workspace.list_jobs();
    if (jobs.empty()) return std::string("No background jobs.\n");
    std::string text;
    for (const auto& job : jobs) {
        text += job.id + "  ";
        if (job.running) text += "running";
        else if (job.signal) text += "signal " + std::to_string(job.signal);
        else text += "exit " + std::to_string(job.exit_code);
        text += "  " + std::to_string(job.output_bytes) + " B  " + job.command + "\n";
    }
    return text;
}

} // namespace（匿名命名空间）

std::string list_sessions(const std::filesystem::path& root) {
    return SessionStore(root, "").list();
}

std::string shell_diagnostics() {
    if (!Workspace::capabilities().shell) return {};
    return "Command shell  " + std::string(Workspace::shell_name()) + "\nShell sandbox  " +
           Workspace::sandbox_info().backend + "\n";
}

GitReviewSnapshot review_snapshot(const Workspace& workspace, std::string_view base,
                                  const WorkspaceHost::Cancelled& cancelled) {
    auto review = workspace.git_review(base, cancelled);
    return {std::move(review.baseline), std::move(review.status), std::move(review.diff), review.truncated};
}

std::string list_skills(const std::filesystem::path& root, const std::vector<std::string>& active) {
    const auto found = discover_skills(root);
    if (found.empty()) return "No skills discovered.\n";
    std::string out;
    for (const auto& info : found) {
        const bool enabled = std::find(active.begin(), active.end(), info.name) != active.end();
        out += info.name + "  [" + info.source + (enabled ? ", active" : "") + "]  " +
               std::to_string(info.bytes) + " B";
        if (!info.description.empty()) out += "  " + info.description;
        out.push_back('\n');
    }
    return out;
}

// Format discovered custom agent profiles for CLI and slash-command output.
// 格式化已发现的自定义代理配置，供 CLI 与斜杠命令输出使用。
std::string list_agents(const std::filesystem::path& root, std::string_view active) {
    const auto found = discover_agent_profiles(root);
    if (found.empty()) return "No custom agents discovered.\n";
    std::string out;
    for (const auto& info : found) {
        const bool enabled = !active.empty() && info.name == active;
        out += info.name + "  [" + info.source + (enabled ? ", active" : "") + "]  " +
               std::to_string(info.bytes) + " B";
        if (!info.description.empty()) out += "  " + info.description;
        out.push_back('\n');
    }
    return out;
}

// Format discovered project and user custom slash commands for /commands output.
// 格式化项目级与用户级自定义斜杠命令列表，供 /commands 输出使用。
std::string list_custom_commands(const std::filesystem::path& root) {
    const auto found = discover_custom_commands(root);
    if (found.empty()) return "No custom commands discovered.\n";
    std::string out;
    for (const auto& info : found) {
        out += "/" + info.name + "  [" + info.source + "]";
        if (!info.argument_hint.empty()) out += "  " + info.argument_hint;
        if (!info.description.empty()) out += "  " + info.description;
        out.push_back('\n');
    }
    return out;
}

std::vector<std::string> verification_labels(const std::vector<VerificationCheck>& checks) {
    std::vector<std::string> labels;
    for (const auto& check : checks) labels.push_back(check.id + "  " + check.command);
    return labels;
}

WorkspaceHost workspace_host(Workspace workspace, const std::filesystem::path& root,
                             const CliOptions& cli, const WorkspaceApprovals& approvals,
                             const Settings& settings, std::optional<OutputSchema> schema) {
    WorkspaceHost host;
    host.permissions.serving = cli.action == CliAction::Serve;
    if (web_fetch_available()) {
        host.permissions.prepare_web_read = [local = approvals.web_allow_loopback](const PromptUrl& link) {
            auto target = web_read_target(link.url, link.github_repo, local);
            return InputRead{{"", "web_fetch", {{"url", std::move(target)}}},
                [link, local](const WorkspaceHost::Cancelled& cancelled) {
                    return fetch_web_context(link.url, link.github_repo, cancelled, local);
                }};
        };
    }
    const auto path = std::filesystem::canonical(root).generic_u8string();
    host.workspace.root_label.assign(path.begin(), path.end());
    const auto sandbox = approvals.sandbox;
    // Local and model commands share configured rules, with separate interactive grants.
    // 本地命令和模型命令共享配置规则，各自保留独立的交互授权。
    if (approvals.edit) host.permissions.approve_undo = console::approver(console::Approval::Undo);
    host.sessions.list_sessions = [root] { return list_sessions(root); };
    host.sessions.new_session_store = [root](std::string_view scope) { return std::make_unique<SessionStore>(root, scope); };
    host.workspace.verification_commands = [workspace] { return verification_labels(workspace.verification_checks()); };
    host.workspace.complete_paths = workspace.make_path_completer();
    if (!cli.no_history) {
        host.preferences.load_recent_models = recent_model_ids;
        host.preferences.remember_models = remember_model_ids;
        host.preferences.load_model_effort = [](std::string_view provider, std::string_view model) {
            const auto level = load_model_effort(provider, model);
            return level ? parse_reasoning_effort(*level) : std::nullopt;
        };
        host.preferences.remember_model_effort = [](std::string_view provider, std::string_view model, ReasoningEffort effort) {
            remember_model_effort(provider, model, reasoning_effort_name(effort));
        };
        host.preferences.load_input_history = [] { return load_prompt_history(); };
        host.preferences.append_input_history = [](const std::string& entry) { append_prompt_history(entry); };
    }
    host.preferences.change_model_preference = [](std::string_view action, std::string_view provider, std::string_view model) {
        std::vector<std::string> favorites;
        update_model_config([&](std::string_view previous) {
            auto next = change_model_preference(previous, action, provider, model);
            favorites = parse_user_config(next).favorite_models;
            return next;
        });
        return favorites;
    };
    if (keychain_supported()) {
        host.preferences.store_provider_key = store_provider_key;
        host.preferences.delete_provider_key = delete_provider_key;
    }
    host.preferences.keychain_name = std::string(keychain_backend_name());
    host.sessions.recent_entries = [root](std::string_view endpoint) {
        return SessionStore(root, endpoint).recent_entries();
    };
    host.sessions.recent_sessions = [root](std::string_view endpoint) {
        return SessionStore(root, endpoint).recent();
    };
    host.workspace.expand_mentions = [workspace](auto prompt, const auto& cancelled) {
        return workspace.expand_mentions(prompt, cancelled);
    };
    host.workspace.export_markdown = [workspace](const auto& path, auto content, const auto& cancelled) {
        workspace.export_file(path, content, cancelled);
    };
    host.workspace.clear_spills = [workspace] { workspace.clear_spills(); };
    if (Workspace::capabilities().shell) {
        host.workspace.shell_diagnostics = shell_diagnostics;
        host.workspace.git_review = [workspace](auto base, const auto& cancelled) {
            return review_snapshot(workspace, base, cancelled);
        };
        if (approvals.command) {
            host.workspace.start_job = [workspace, sandbox, approve = approvals.command](auto command, const auto& cancelled) {
                return workspace.start_job(std::move(command), approve, cancelled, sandbox);
            };
            host.workspace.run_shell_command = [workspace, sandbox, approve = approvals.command](std::string command, const auto& cancelled) {
                return workspace.run_command(std::move(command), 30, approve, cancelled, sandbox,
                                             CommandOrigin::Terminal);
            };
        }
        host.workspace.list_jobs = [workspace] { return list_jobs(workspace); };
        host.workspace.read_job = [workspace](auto id) { return workspace.read_job(id); };
        host.workspace.stop_job = [workspace](auto id) { return workspace.stop_job(id); };
    }
    host.workspace.load_attachment = [root](std::string_view raw_path) {
        std::filesystem::path target(std::u8string(raw_path.begin(), raw_path.end()));
        if (!target.is_absolute()) target = root / target;
        return load_attachment(target);
    };
    host.workspace.load_clipboard_attachment = load_clipboard_attachment;
    host.workspace.edit_in_external_editor = edit_prompt_in_editor;
    if (schema) {
        host.extensions.output_schema_json = schema->raw_json;
        host.extensions.validate_output = [value = std::move(*schema)](auto answer) -> std::optional<std::string> {
            if (auto mismatch = validate_json_output(value, answer))
                return "Output schema validation failed: " + *mismatch;
            return std::nullopt;
        };
    }
    host.extensions.list_skills = [root](const auto& active) { return list_skills(root, active); };
    host.extensions.validate_skill = [root](auto name) { static_cast<void>(load_skill(root, name)); };
    host.extensions.build_skill_instructions = [root](const auto& names) {
        std::vector<SkillDocument> docs;
        docs.reserve(names.size());
        for (const auto& name : names) docs.push_back(load_skill(root, name));
        return format_active_skills(docs);
    };
    // Wire progressive skill discovery and on-demand loading for the model turn.
    // 绑定渐进式技能目录发现与按需加载回调，供模型轮次使用。
    host.extensions.discover_skill_catalog = [root](const std::vector<std::string>& active) {
        std::vector<SkillInfo> available;
        for (auto& info : discover_skills(root)) {
            if (std::find(active.begin(), active.end(), info.name) == active.end())
                available.push_back(std::move(info));
        }
        return format_skill_catalog(available);
    };
    host.extensions.load_skill_text = [root](std::string_view name) {
        return format_active_skills({load_skill(root, name)});
    };
    // Wire custom agent profile discovery, loading, and catalog formatting.
    // 绑定自定义代理配置的发现、加载与列表格式化回调。
    host.extensions.discover_agent_profiles = [root] { return discover_agent_profiles(root); };
    host.extensions.load_agent_profile = [root](std::string_view name) { return load_agent_profile(root, name); };
    host.extensions.list_agents = [root](std::string_view active) { return list_agents(root, active); };
    // Wire project and user custom slash commands (.mint/commands/*.md, etc.).
    // 绑定项目级与用户级自定义斜杠命令（.mint/commands/*.md 等）。
    host.extensions.list_custom_commands = [root] { return list_custom_commands(root); };
    host.extensions.expand_custom_command = [root](std::string_view name, std::string_view argument)
        -> std::optional<std::string> {
        const auto doc = try_load_custom_command(root, name);
        if (!doc) return std::nullopt;
        return expand_custom_command(*doc, argument);
    };

    // Merge settings.json hooks (when not in plan mode) with CLI --hook overrides.
    // 非规划模式下合并 settings.json 中的钩子，并由 CLI --hook 按事件覆盖。
    std::map<std::string, std::string> hooks;
    if (!cli.plan_only && Workspace::capabilities().shell) hooks = settings.hooks;
    for (const auto& [event, cmd] : cli.hooks) hooks[event] = cmd;
    if (!hooks.empty() && Workspace::capabilities().shell) {
        const auto timeout = static_cast<std::int64_t>(budget_env_count("MINT_HOOK_TIMEOUT_SECONDS", 5, 1, 30));
        host.extensions.has_pre_tool_hook = hooks.contains("pre_tool");
        host.extensions.has_post_tool_hook = hooks.contains("post_tool");
        host.extensions.has_stop_hook = hooks.contains("stop");
        host.extensions.run_hook = [workspace, hooks = std::move(hooks), timeout, sandbox](
                auto event, auto model, auto session, auto detail, auto arguments_json,
                const auto& cancelled) -> HookDecision {
            const auto it = hooks.find(std::string(event));
            if (it == hooks.end()) return {};
            const auto payload = format_hook_payload(event, model, session, detail, arguments_json);
            const auto result = workspace.run_hook(it->second, event, payload, timeout, cancelled, sandbox);
            auto decision = parse_hook_output(result.output, result.exit_code, result.timed_out, result.signal);
            if (result.timed_out && decision.reason.empty())
                decision.reason = "hook timed out after " + std::to_string(timeout) + " s.";
            return decision;
        };
    }
    return host;
}

} // namespace mint::app（命名空间结束）
