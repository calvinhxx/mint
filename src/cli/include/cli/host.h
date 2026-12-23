#pragma once

#include "cli/console.h"
#include "protocol/events.h"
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

struct WorkspaceHost {
    using Cancelled = std::function<bool()>;

    std::function<std::string(std::string_view, const Cancelled&)> expand_mentions{};
    std::function<GitReviewSnapshot(std::string_view, const Cancelled&)> git_review{};
    std::function<void(const std::string&, std::string_view, const Cancelled&)> export_markdown{};
    std::function<void()> clear_spills{};
    std::function<std::string()> permission_report{};
    std::function<PermissionSnapshot()> permission_snapshot{};
    std::shared_ptr<WebAccess> web{};
    bool serving = false;
    std::function<void(console::ApprovalPrompter)> set_approval_prompter{};
    std::function<InputRead(const PromptUrl&)> prepare_web_read{};
    std::function<void()> reset_permissions{};
    std::string configuration{};
    std::function<bool(std::string_view)> approve_undo{};
    std::function<std::string(std::string, const Cancelled&)> start_job{};
    std::function<std::string()> list_jobs{};
    std::function<std::string(std::string_view)> read_job{};
    std::function<std::string(std::string_view)> stop_job{};
    std::function<std::string(std::string, const Cancelled&)> run_shell_command{};
    std::function<std::string()> list_mcp{};
    std::function<std::string()> list_lsp{};
    std::function<std::optional<std::string>(std::string_view)> validate_output{};
    std::string output_schema_json{};
    std::function<Attachment(std::string_view)> load_attachment{};
    std::function<std::string(const std::vector<std::string>&)> list_skills{};
    std::function<void(std::string_view)> validate_skill{};
    std::function<std::string(const std::vector<std::string>&)> build_skill_instructions{};
    std::function<std::optional<std::string>(std::string_view event, std::string_view model,
                                             std::string_view session, std::string_view detail,
                                             std::string_view arguments_json,
                                             const Cancelled&)> run_hook{};
    bool has_pre_tool_hook = false;
    bool has_post_tool_hook = false;
    std::function<std::string()> list_sessions{};
    std::function<std::unique_ptr<SessionRepository>(std::string_view scope)> new_session_store{};
    std::function<std::vector<std::string>()> verification_commands{};
    std::function<std::vector<std::string>(std::string_view query, std::size_t limit)> complete_paths{};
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
    std::function<std::vector<std::string>(std::string_view)> recent_sessions{};
    std::string root_label{};
    std::function<std::vector<std::pair<std::string, std::string>>(std::string_view)> recent_entries{};
};

std::string format_review_preview(const GitReviewSnapshot& review);
std::string build_review_prompt(const GitReviewSnapshot& review);

} // namespace mint（命名空间结束）
