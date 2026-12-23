#include "workspace/workspace.h"
#include "core/cancellation.h"
#include "core/text.h"
#include "shell_process.h"

#include <chrono>
#include <stdexcept>
#include <vector>

namespace mint {

std::filesystem::path Workspace::create_worktree(std::string_view name, const std::function<bool()>& cancelled) const {
    using namespace std::chrono_literals;
    if (name.empty() || name.size() > 48 || name.front() == '-' ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != name.npos)
        throw std::runtime_error("Use a worktree name of 1-48 letters, digits, hyphens or underscores.");
    const ShellDirectory directory(root_path());
    const auto prefix = directory.run_git({"rev-parse", "--show-prefix"}, 5s, 4096, cancelled);
    if (prefix.timed_out || prefix.exit_code != 0 || prefix.signal || prefix.truncated ||
        prefix.output.find_first_not_of("\r\n") != prefix.output.npos)
        throw std::runtime_error("Start --worktree from a Git project root.");
    const auto target = root_path().parent_path() / (root_path().filename().string() + "-mint-" + std::string(name));
    if (std::filesystem::symlink_status(target).type() != std::filesystem::file_type::not_found)
        throw std::runtime_error("Worktree path already exists. Use --cwd to reuse it.");
    // Never force an existing branch, copy uncommitted edits or remove user files on failure.
    // 不强制重置已有分支，不复制未提交的编辑，也不在失败时删除用户文件。
    const auto result = directory.run_git({"-c", "core.hooksPath=/dev/null", "worktree", "add", "--no-track",
                                           "-b", "mint/" + std::string(name), target.string(), "HEAD"},
                                          60s, 4096, cancelled);
    if (result.timed_out || result.signal || result.exit_code)
        throw std::runtime_error("Could not create a new worktree. Check git worktree list and the branch name.\n" +
                                 clean_output(result.diagnostics.empty() ? result.output : result.diagnostics));
    return target;
}

GitReview Workspace::git_review(std::string_view base, const std::function<bool()>& cancelled) const {
    using namespace std::chrono_literals;
    if (!base.empty()) {
        if (base.size() > 128 || base.starts_with('-') || base.find("@{") != base.npos)
            throw std::runtime_error("Invalid Git base revision.");
        for (const char ch : base) {
            const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                            (ch >= '0' && ch <= '9') ||
                            std::string_view("._/~^-").find(ch) != std::string_view::npos;
            if (!ok) throw std::runtime_error("Invalid Git base revision.");
        }
    }
    check_cancelled(cancelled);
    const ShellDirectory directory(root_path());
    const auto inside = directory.run_git({"rev-parse", "--is-inside-work-tree"}, 5s, 256, cancelled);
    if (inside.timed_out || inside.signal || inside.exit_code != 0)
        throw std::runtime_error("Not inside a Git repository.");

    GitReview review;
    const auto status = directory.run_git({"status", "--porcelain=v1", "-b", "--untracked-files=all"}, 10s, 8192, cancelled);
    if (status.timed_out || status.signal || status.exit_code != 0)
        throw std::runtime_error("Failed to read Git status.");
    review.status = clean_output(status.output);
    review.truncated = status.truncated;

    std::vector<std::string> diff_args{"diff", "--no-ext-diff", "--no-textconv"};
    if (base.empty()) {
        const auto head = directory.run_git({"rev-parse", "--verify", "-q", "HEAD"}, 5s, 256, cancelled);
        if (!head.timed_out && !head.signal && head.exit_code == 0) {
            review.baseline = "working tree vs HEAD";
            diff_args.emplace_back("HEAD");
        } else {
            review.baseline = "staged changes (unborn HEAD)";
            diff_args.emplace_back("--cached");
        }
    } else {
        const std::string ref(base);
        const auto resolved = directory.run_git({"rev-parse", "--verify", "-q", ref + "^{commit}"}, 5s, 256, cancelled);
        if (resolved.timed_out || resolved.signal || resolved.exit_code != 0)
            throw std::runtime_error("Unknown Git base revision: " + ref);
        review.baseline = "working tree vs " + ref;
        diff_args.push_back(ref);
    }

    const auto diff = directory.run_git(diff_args, 15s, 32 * 1024, cancelled);
    if (diff.timed_out || diff.signal || diff.exit_code != 0)
        throw std::runtime_error("Failed to read Git diff.");
    review.diff = clean_output(diff.output);
    review.truncated = review.truncated || diff.truncated;

    // Clear branch-only status header when there are no file changes or diff.
    // 无文件变更和差异时清空仅含分支名的状态行。
    if (review.diff.empty()) {
        bool only_header = true;
        std::size_t pos = 0;
        while (pos < review.status.size()) {
            const auto nl = review.status.find('\n', pos);
            const auto line = std::string_view(review.status).substr(
                pos, nl == review.status.npos ? review.status.size() - pos : nl - pos);
            if (!line.empty() && !line.starts_with("## ")) {
                only_header = false;
                break;
            }
            if (nl == review.status.npos) break;
            pos = nl + 1;
        }
        if (only_header) review.status.clear();
    }
    return review;
}

} // namespace mint（命名空间结束）
