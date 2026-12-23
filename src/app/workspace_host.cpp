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
#include "workspace/attachments.h"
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

std::vector<std::string> verification_labels(const std::vector<VerificationCheck>& checks) {
    std::vector<std::string> labels;
    for (const auto& check : checks) labels.push_back(check.id + "  " + check.command);
    return labels;
}

WorkspaceHost workspace_host(Workspace workspace, const std::filesystem::path& root,
                             const CliOptions& cli, const WorkspaceApprovals& approvals,
                             const Settings& settings, std::optional<OutputSchema> schema) {
    WorkspaceHost host;
    host.serving = cli.action == CliAction::Serve;
    if (web_fetch_available()) {
        host.prepare_web_read = [local = approvals.web_allow_loopback](const PromptUrl& link) {
            auto target = web_read_target(link.url, link.github_repo, local);
            return InputRead{{"", "web_fetch", {{"url", std::move(target)}}},
                [link, local](const WorkspaceHost::Cancelled& cancelled) {
                    return fetch_web_context(link.url, link.github_repo, cancelled, local);
                }};
        };
    }
    const auto path = std::filesystem::canonical(root).generic_u8string();
    host.root_label.assign(path.begin(), path.end());
    const auto sandbox = approvals.sandbox;
    // Bind local actions to the same grants as model tools. Every action still prompts separately.
    // 本地操作与模型工具共用同一份授权，每次操作仍单独请求确认。
    if (approvals.edit) host.approve_undo = console::approver(console::Approval::Undo);
    host.list_sessions = [root] { return list_sessions(root); };
    host.new_session_store = [root](std::string_view scope) { return std::make_unique<SessionStore>(root, scope); };
    host.verification_commands = [workspace] { return verification_labels(workspace.verification_checks()); };
    host.complete_paths = workspace.make_path_completer();
    if (!cli.no_history) {
        host.load_recent_models = recent_model_ids;
        host.remember_models = remember_model_ids;
        host.load_model_effort = [](std::string_view provider, std::string_view model) {
            const auto level = load_model_effort(provider, model);
            return level ? parse_reasoning_effort(*level) : std::nullopt;
        };
        host.remember_model_effort = [](std::string_view provider, std::string_view model, ReasoningEffort effort) {
            remember_model_effort(provider, model, reasoning_effort_name(effort));
        };
        host.load_input_history = [] { return load_prompt_history(); };
        host.append_input_history = [](const std::string& entry) { append_prompt_history(entry); };
    }
    host.change_model_preference = [](std::string_view action, std::string_view provider, std::string_view model) {
        std::vector<std::string> favorites;
        update_model_config([&](std::string_view previous) {
            auto next = change_model_preference(previous, action, provider, model);
            favorites = parse_user_config(next).favorite_models;
            return next;
        });
        return favorites;
    };
    if (keychain_supported()) host.store_provider_key = store_provider_key;
    host.recent_entries = [root](std::string_view endpoint) {
        return SessionStore(root, endpoint).recent_entries();
    };
    host.recent_sessions = [root](std::string_view endpoint) {
        return SessionStore(root, endpoint).recent();
    };
    host.expand_mentions = [workspace](auto prompt, const auto& cancelled) {
        return workspace.expand_mentions(prompt, cancelled);
    };
    host.export_markdown = [workspace](const auto& path, auto content, const auto& cancelled) {
        workspace.export_file(path, content, cancelled);
    };
    host.clear_spills = [workspace] { workspace.clear_spills(); };
    if (Workspace::capabilities().shell) {
        host.git_review = [workspace](auto base, const auto& cancelled) {
            return review_snapshot(workspace, base, cancelled);
        };
        if (approvals.command) {
            host.start_job = [workspace, sandbox, approve = approvals.command](auto command, const auto& cancelled) {
                return workspace.start_job(std::move(command), approve, cancelled, sandbox);
            };
            host.run_shell_command = [workspace, sandbox, approve = approvals.command](std::string command, const auto& cancelled) {
                return workspace.run_command(std::move(command), 30, approve, cancelled, sandbox);
            };
        }
        host.list_jobs = [workspace] { return list_jobs(workspace); };
        host.read_job = [workspace](auto id) { return workspace.read_job(id); };
        host.stop_job = [workspace](auto id) { return workspace.stop_job(id); };
    }
    host.load_attachment = [root](std::string_view raw_path) {
        std::filesystem::path target(std::u8string(raw_path.begin(), raw_path.end()));
        if (!target.is_absolute()) target = root / target;
        return load_attachment(target);
    };
    if (schema) {
        host.output_schema_json = schema->raw_json;
        host.validate_output = [value = std::move(*schema)](auto answer) -> std::optional<std::string> {
            if (auto mismatch = validate_json_output(value, answer))
                return "Output schema validation failed: " + *mismatch;
            return std::nullopt;
        };
    }
    host.list_skills = [root](const auto& active) { return list_skills(root, active); };
    host.validate_skill = [root](auto name) { static_cast<void>(load_skill(root, name)); };
    host.build_skill_instructions = [root](const auto& names) {
        std::vector<SkillDocument> docs;
        docs.reserve(names.size());
        for (const auto& name : names) docs.push_back(load_skill(root, name));
        return format_active_skills(docs);
    };

    // Merge settings.json hooks (when not in plan mode) with CLI --hook overrides.
    // 非规划模式下合并 settings.json 中的钩子，并由 CLI --hook 按事件覆盖。
    std::map<std::string, std::string> hooks;
    if (!cli.plan_only && Workspace::capabilities().shell) hooks = settings.hooks;
    for (const auto& [event, cmd] : cli.hooks) hooks[event] = cmd;
    if (!hooks.empty() && Workspace::capabilities().shell) {
        const auto timeout = static_cast<std::int64_t>(budget_env_count("MINT_HOOK_TIMEOUT_SECONDS", 5, 1, 30));
        host.has_pre_tool_hook = hooks.contains("pre_tool");
        host.has_post_tool_hook = hooks.contains("post_tool");
        host.run_hook = [workspace, hooks = std::move(hooks), timeout, sandbox](
                auto event, auto model, auto session, auto detail, auto arguments_json,
                const auto& cancelled) -> std::optional<std::string> {
            const auto it = hooks.find(std::string(event));
            if (it == hooks.end()) return std::nullopt;
            const auto payload = format_hook_payload(event, model, session, detail, arguments_json);
            const auto result = workspace.run_hook(it->second, event, payload, timeout, cancelled, sandbox);
            if (result.ok()) return std::nullopt;
            if (result.timed_out) return "hook timed out after " + std::to_string(timeout) + " s.";
            if (result.signal) return "hook terminated by signal " + std::to_string(result.signal) + ".";
            if (!result.output.empty()) return result.output;
            return "hook exited with code " + std::to_string(result.exit_code) + ".";
        };
    }
    return host;
}

} // namespace mint::app（命名空间结束）
