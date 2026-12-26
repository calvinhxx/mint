#pragma once

#include "cli/console.h"
#include "protocol/events.h"
#include "core/agent_profile.h"
#include "core/model.h"
#include "core/project.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mint {

class SessionRepository;
class WebAccess;
struct InputRead;
struct PromptUrl;

// The entry point binds the workspace. The CLI reads a fresh snapshot for each question.
// 入口负责绑定工作区，命令行在每次提问时读取新快照。
struct ProjectSource {
    std::function<ProjectResolver()> start{};
    bool enabled = true;
    std::string scope = ".";

    std::string describe(bool preview = false, std::string_view path = {}) const;
};

struct GitReviewSnapshot {
    std::string baseline;
    std::string status;
    std::string diff;
    bool truncated = false;

    bool empty() const noexcept { return diff.empty() && status.empty(); }
    bool has_untracked() const noexcept { return status.starts_with("?? ") || status.find("\n?? ") != status.npos; }
    bool names_only() const noexcept { return diff.empty() && has_untracked(); }
};

struct WorkspaceOps {
    using Cancelled = std::function<bool()>;

    std::function<std::string(std::string_view, const Cancelled&)> expand_mentions{};
    std::function<GitReviewSnapshot(std::string_view, const Cancelled&)> git_review{};
    std::function<void(const std::string&, std::string_view, const Cancelled&)> export_markdown{};
    std::function<void()> clear_spills{};
    std::function<std::string(std::string, const Cancelled&)> start_job{};
    std::function<std::string()> list_jobs{};
    std::function<std::string(std::string_view)> read_job{};
    std::function<std::string(std::string_view)> stop_job{};
    std::function<std::string(std::string, const Cancelled&)> run_shell_command{};
    std::function<std::string()> shell_diagnostics{};
    std::function<std::vector<std::string>()> verification_commands{};
    std::function<std::vector<std::string>(std::string_view query, std::size_t limit)> complete_paths{};
    std::function<Attachment(std::string_view)> load_attachment{};
    std::function<Attachment()> load_clipboard_attachment{};
    std::function<std::optional<std::string>(std::string_view)> edit_in_external_editor{};
    // Shared sink bound by the active CLI Display to show live command output in TUI mode.
    // 由当前 CLI Display 绑定的共享接收器，用于在全屏模式下展示实时命令输出。
    std::shared_ptr<std::function<void(std::string_view)>> command_output_sink{};
    std::string root_label{};
};

struct ExtensionHost {
    using Cancelled = std::function<bool()>;

    std::function<std::string()> list_mcp{};
    std::function<std::string()> list_lsp{};
    std::function<std::string(const std::vector<std::string>&)> list_skills{};
    std::function<void(std::string_view)> validate_skill{};
    std::function<std::string(const std::vector<std::string>&)> build_skill_instructions{};
    std::function<std::string(std::string_view)> load_skill_text{};
    std::function<std::string(const std::vector<std::string>&)> discover_skill_catalog{};
    std::function<std::string(std::string_view active_agent)> list_agents{};
    std::function<std::vector<AgentProfile>()> discover_agent_profiles{};
    std::function<AgentProfile(std::string_view name)> load_agent_profile{};
    std::function<std::string()> list_custom_commands{};
    std::function<std::optional<std::string>(std::string_view name, std::string_view argument)> expand_custom_command{};
    std::function<HookDecision(std::string_view event, std::string_view model,
                               std::string_view session, std::string_view detail,
                               std::string_view arguments_json,
                               const Cancelled&)> run_hook{};
    bool has_pre_tool_hook = false;
    bool has_post_tool_hook = false;
    bool has_stop_hook = false;
    std::function<std::optional<std::string>(std::string_view)> validate_output{};
    std::string output_schema_json{};
};

struct SessionHost {
    std::function<std::string()> list_sessions{};
    std::function<std::unique_ptr<SessionRepository>(std::string_view scope)> new_session_store{};
    std::function<std::vector<std::pair<std::string, std::string>>(std::string_view)> recent_entries{};
    std::function<std::vector<std::string>(std::string_view)> recent_sessions{};
};

struct PreferenceHost {
    std::function<std::vector<std::string>()> load_input_history{};
    std::function<void(const std::string&)> append_input_history{};
    ReasoningEffort default_reasoning_effort = ReasoningEffort::Default;
    std::function<std::vector<std::string>()> load_recent_models{};
    std::function<std::vector<std::string>(const std::string&, const std::string&)> remember_models{};
    std::function<std::optional<ReasoningEffort>(std::string_view provider, std::string_view model)> load_model_effort{};
    std::function<void(std::string_view provider, std::string_view model, ReasoningEffort)> remember_model_effort{};
    std::function<std::vector<std::string>(std::string_view action, std::string_view provider,
                                            std::string_view model)> change_model_preference{};
    std::function<void(std::string_view provider, std::string_view key)> store_provider_key{};
    std::function<void(std::string_view provider)> delete_provider_key{};
    std::string keychain_name{};
};

struct PermissionHost {
    std::function<std::string()> permission_report{};
    std::function<PermissionSnapshot()> permission_snapshot{};
    std::shared_ptr<WebAccess> web{};
    bool serving = false;
    std::function<void(console::ApprovalPrompter)> set_approval_prompter{};
    std::function<InputRead(const PromptUrl&)> prepare_web_read{};
    std::function<void()> reset_permissions{};
    std::string configuration{};
    std::function<bool(std::string_view)> approve_undo{};
    std::function<void(std::string_view capability, bool enabled)> set_capability{};
    std::function<void(std::string_view mode)> set_permission_mode{};
    std::function<bool(std::string_view capability)> capability_enabled{};
};

// Grouped host callbacks separating workspace I/O, extensions, sessions, preferences, and permissions.
// 按职责分组的宿主回调：工作区操作、扩展、会话、偏好设置与权限控制。
struct WorkspaceHost {
    using Cancelled = std::function<bool()>;

    WorkspaceOps workspace{};
    ExtensionHost extensions{};
    SessionHost sessions{};
    PreferenceHost preferences{};
    PermissionHost permissions{};
};

std::string format_review_preview(const GitReviewSnapshot& review);
std::string build_review_prompt(const GitReviewSnapshot& review);

} // namespace mint（命名空间结束）
