#include "workspace/workspace.h"

#include <stdexcept>

namespace mint {
namespace {

[[noreturn]] void unavailable() { throw std::runtime_error("Shell commands are unavailable in this build."); }

} // namespace（匿名命名空间）

ShellSandboxInfo Workspace::sandbox_info() noexcept { return {false, "unavailable (shell disabled in build)"}; }
std::string_view Workspace::shell_name() noexcept { return MINT_SHELL_NAME; }
void Workspace::validate_command(std::string_view) { unavailable(); }

std::string Workspace::run_command(std::string, std::int64_t, const ApproveCommand&,
                                   const std::function<bool()>&, ShellSandbox, CommandOrigin,
                                   std::string, std::function<void(std::string_view)>) const { unavailable(); }
std::string Workspace::start_job(std::string, const ApproveCommand&, const std::function<bool()>&,
                                 ShellSandbox) const { unavailable(); }
std::vector<BackgroundJobInfo> Workspace::list_jobs() const { return {}; }
std::string Workspace::read_job(std::string_view) const { unavailable(); }
std::string Workspace::stop_job(std::string_view) const { unavailable(); }
void Workspace::stop_all_jobs() const {}

HookResult Workspace::run_hook(std::string, std::string_view, std::string_view, std::int64_t,
                              const std::function<bool()>&, ShellSandbox) const {
    throw std::runtime_error("Lifecycle hooks are unavailable in this build.");
}

std::filesystem::path Workspace::create_worktree(std::string_view, const std::function<bool()>&) const {
    unavailable();
}

GitReview Workspace::git_review(std::string_view, const std::function<bool()>&) const {
    throw std::runtime_error("Git review is unavailable in this build.");
}

} // namespace mint（命名空间结束）
