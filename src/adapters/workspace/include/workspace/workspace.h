#pragma once

#include "workspace/edit.h"
#include "workspace/process.h"
#include "workspace/worker_batch.h"
#include "checkpoints/checkpoints.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

class EditHistory;
class JobStore;

struct WorkspaceCapabilities {
    bool edit;
    bool shell;
};

struct VerificationCheck {
    std::string id;
    std::string command;
};

enum class SearchMode { Content, FilesWithMatches, Count };

struct SearchOptions {
    bool case_sensitive = true;
    std::string glob{};
    bool regex = false;
    std::size_t context_lines = 0;
    SearchMode mode = SearchMode::Content;
};

class Workspace {
public:
    static WorkspaceCapabilities capabilities() noexcept;
    static std::string_view shell_name() noexcept;
    static ShellSandboxInfo sandbox_info() noexcept;
    static void validate_command(std::string_view command);
    explicit Workspace(std::filesystem::path root);
    std::vector<VerificationCheck> verification_checks() const;
    std::vector<std::string> verification_commands() const;
    // Copies share the binding. Enable between turns, before running any file edits.
    // 工作区副本共享绑定。请在轮次之间、执行任何文件编辑之前启用。
    std::shared_ptr<Checkpoints> enable_checkpoints();
    std::string list_files(const std::string& relative,
                           const std::function<bool()>& cancelled = {}) const;
    std::string find_files(const std::string& relative, const std::string& glob = "",
                           std::size_t limit = 100, const std::function<bool()>& cancelled = {}) const;
    // The lazy index is shared by copies of the callable. It never returns file contents.
    // 补全函数的所有副本共享同一个惰性索引。索引仅提供路径，不读取文件正文。
    using PathCompleter = std::function<std::vector<std::string>(std::string_view, std::size_t)>;
    PathCompleter make_path_completer(std::chrono::milliseconds refresh = std::chrono::seconds(3)) const;
    std::vector<std::string> list_paths(std::size_t limit = 2000,
                                        const std::function<bool()>& cancelled = {}) const;
    std::string read_file(const std::string& relative, std::size_t offset = 1,
                          std::size_t limit = 100, const std::function<bool()>& cancelled = {}) const;
    std::string search(const std::string& relative, const std::string& pattern,
                       std::size_t limit = 30, const std::function<bool()>& cancelled = {},
                       const SearchOptions& options = {}) const;
    std::string apply(const EditRequest& request, const ApproveEdit& approve,
                      const std::function<bool()>& cancelled = {}) const;
    std::string apply_edits(const MultiEditRequest& request, const ApproveEdit& approve,
                            const std::function<bool()>& cancelled = {}) const;
    std::string delete_file(const std::string& relative, const ApproveEdit& approve,
                            const std::function<bool()>& cancelled = {}) const;
    std::string move_file(const std::string& from_relative, const std::string& to_relative,
                          const ApproveEdit& approve, const std::function<bool()>& cancelled = {},
                          bool create_parents = false) const;
    WorkerFile worker_file(const std::string& relative, bool create,
                           const std::function<bool()>& cancelled = {}) const;
    void publish_workers(const std::vector<WorkerFile>& files, const ApproveEdit& approve,
                         const std::function<void()>& verify, const std::function<bool()>& cancelled = {}) const;
    std::string run_command(std::string command, std::int64_t timeout_seconds,
                            const ApproveCommand& approve, const std::function<bool()>& cancelled = {},
                            ShellSandbox sandbox = ShellSandbox::Off, CommandOrigin origin = CommandOrigin::Model,
                            std::string cwd = {}, std::function<void(std::string_view)> on_output = {}) const;
    std::string read_spill(const std::string& id, std::size_t offset = 0, std::size_t limit = 4096,
                           const std::function<bool()>& cancelled = {}) const;
    void clear_spills() const;
    std::string start_job(std::string command, const ApproveCommand& approve,
                          const std::function<bool()>& cancelled = {},
                          ShellSandbox sandbox = ShellSandbox::Off) const;
    std::vector<BackgroundJobInfo> list_jobs() const;
    std::string read_job(std::string_view id) const;
    std::string stop_job(std::string_view id) const;
    void stop_all_jobs() const;
    HookResult run_hook(std::string command, std::string_view event, std::string_view payload_json,
                        std::int64_t timeout_seconds = 5, const std::function<bool()>& cancelled = {},
                        ShellSandbox sandbox = ShellSandbox::Off) const;
    std::string expand_mentions(std::string_view prompt,
                                const std::function<bool()>& cancelled = {}) const;
    void export_file(const std::string& relative, std::string_view content,
                     const std::function<bool()>& cancelled = {}) const;
    std::filesystem::path create_worktree(std::string_view name, const std::function<bool()>& cancelled = {}) const;
    GitReview git_review(std::string_view base = "",
                         const std::function<bool()>& cancelled = {}) const;

private:
    std::filesystem::path resolve(const std::string& relative, const std::function<bool()>& cancelled) const;
    const std::filesystem::path& root_path() const noexcept;
    std::shared_ptr<EditHistory> active_history() const;
    std::string store_spill(std::string content, bool capped) const;
    void record_read(const std::filesystem::path& relative, std::string_view contents) const;
    void record_read_hash(const std::filesystem::path& relative, std::uint64_t hash) const;
    void forget_read_hash(const std::filesystem::path& relative) const;
    std::optional<std::uint64_t> last_read_hash(const std::filesystem::path& relative) const;
    struct State;
    std::shared_ptr<State> state_;
    JobStore& jobs() const noexcept;
    void approve_command(const ApproveCommand& approve, const CommandApproval& request,
                         const std::function<bool()>& cancelled, const char* declined) const;
};

} // namespace mint（命名空间结束）
