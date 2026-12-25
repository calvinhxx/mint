#include "workspace/workspace.h"
#include "checkpoint_diff.h"
#include "edit_history.h"
#include "checkpoints/checkpoint_hunks.h"
#include "core/cancellation.h"
#include "core/tool.h"
#include "files/paths.h"
#include "files/text_file.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {
namespace fs = std::filesystem;
namespace {

struct Candidate {
    fs::path path;
    std::string name;
    bool create;
    edit_file::Snapshot original;
    std::string contents;
    std::string preview;
};

std::string preview(const WorkerFile& file) {
    const auto hunks = checkpoint_hunks(file.before, file.after);
    std::size_t lines = 0;
    for (const auto& block : hunks.blocks) lines += block.before.count + block.after.count;
    if (hunks.truncated || lines > 400)
        throw std::runtime_error("Worker merge preview exceeds the change limit for " + file.path);
    auto diff = checkpoint_diff(file.path, file.create, file.before, file.after, {}, false, true, &hunks);
    if (diff.empty() || diff.starts_with("[invalid diff path]") || diff.ends_with("[diff truncated]\n") ||
        diff.ends_with("[diff hidden: unsupported control characters]\n"))
        throw std::runtime_error("Cannot preview the entire worker merge for " + file.path);
    return diff;
}

void check_original(const fs::path& root, const Candidate& edit) {
    try {
        const auto live = edit_file::read(root, edit.path, edit.create);
        if (edit.create ? edit_file::same_absence(edit.original, live)
                        : edit_file::same_version(edit.original, live)) return;
    } catch (const std::runtime_error&) {
        // A missing or inaccessible target is also a conflict. Do not substitute another path.
        // 目标丢失或无法访问也视为冲突，不能改用其他路径。
    }
    throw std::runtime_error("Worker merge conflict: baseline changed for " + edit.name);
}

} // namespace（匿名命名空间）

WorkerFile Workspace::worker_file(const std::string& relative, bool create,
                                  const std::function<bool()>& cancelled) const {
    if (relative.size() > CheckpointArchive::max_path || relative.ends_with('/') || relative.ends_with("/."))
        throw std::runtime_error("Invalid worker edit path.");
    const auto path = resolve(relative, cancelled).lexically_relative(root_path());
    auto name = workspace_detail::utf8(path);
    if (!CheckpointArchive::valid_path(name)) throw std::runtime_error("Invalid worker edit path.");
    auto snapshot = edit_file::read(root_path(), path, create);
    if (!workspace_detail::valid_file_text(snapshot.bytes, cancelled)) throw std::runtime_error("Expected UTF-8 text");
    return {std::move(name), create, snapshot.bytes, std::move(snapshot.bytes), std::move(snapshot.identity)};
}

void Workspace::publish_workers(const std::vector<WorkerFile>& files, const ApproveEdit& approve,
                                const std::function<void()>& verify, const std::function<bool()>& cancelled) const {
    auto history = active_history();
    if (!history) {
        // Unnamed one-shot calls need the same guarded rollback even without a persistent checkpoint.
        // 未命名单次调用没有持久检查点，但仍需要同样的条件回滚。
        history = std::make_shared<EditHistory>(root_path());
        history->begin_turn();
    }
    history->publish_workers(files, approve, verify, cancelled);
    for (const auto& file : files)
        record_read(fs::path(std::u8string(file.path.begin(), file.path.end())), file.after);
}

void EditHistory::publish_workers(const std::vector<WorkerFile>& files, const ApproveEdit& approve,
                                  const std::function<void()>& verify, const std::function<bool()>& cancelled) {
    const Operation operation(busy_);
    if (!active_) throw std::logic_error("Start a checkpoint turn before merging.");
    if (!files.empty() && !approve) throw std::runtime_error("Worker merges require edit approval.");
    if (files.size() > CheckpointArchive::max_files) throw std::runtime_error("Too many worker files.");
    auto& changes = history_.back().files;
    std::size_t count = changes.size(), bytes = history_.back().bytes();
    std::vector<Candidate> batch;
    batch.reserve(files.size());
    for (const auto& file : files) {
        check_cancelled(cancelled);
        if (!CheckpointArchive::valid_path(file.path) || !file.identity ||
            (file.create ? !file.before.empty() : file.before == file.after) ||
            file.before.size() > workspace_detail::max_file || file.after.size() > workspace_detail::max_file ||
            !workspace_detail::valid_file_text(file.before, cancelled) ||
            !workspace_detail::valid_file_text(file.after, cancelled))
            throw std::runtime_error("Invalid worker merge candidate.");
        const fs::path path(std::u8string(file.path.begin(), file.path.end()));
        edit_file::Snapshot original{file.before, file.identity};
        for (const auto& prior : batch) {
            if (edit_file::same_name(prior.path, path) || edit_file::same_target(prior.original, original))
                throw std::runtime_error("Worker merge conflict: duplicate target " + file.path);
        }
        check_edit(path, original, file.after.size());
        const auto prior = std::ranges::find(changes, path, &Change::path);
        if (prior == changes.end()) {
            ++count;
            bytes += file.before.size();
        } else bytes -= prior->after.bytes.size();
        bytes += file.after.size();
        if (count > CheckpointArchive::max_files || bytes > CheckpointArchive::max_bytes)
            throw std::runtime_error("Worker merge exceeds checkpoint capacity.");
        batch.push_back({path, file.path, file.create, std::move(original), file.after, preview(file)});
        check_original(root_, batch.back());
    }
    // No filesystem writes until every preview is accepted and every baseline has been checked again.
    // 所有预览获批且全部基线复核通过后才能写入文件系统。
    for (const auto& edit : batch) {
        check_cancelled(cancelled);
        const bool accepted = approve({edit.name, edit.preview, edit.create});
        check_cancelled(cancelled);
        if (!accepted) throw std::runtime_error("User declined the worker merge. No files written.");
    }
    for (const auto& edit : batch) {
        check_cancelled(cancelled);
        check_original(root_, edit);
    }

    const auto check_published = [&] {
        check_cancelled(cancelled);
        for (const auto& edit : batch) {
            const auto change = std::ranges::find(changes, edit.path, &Change::path);
            if (change == changes.end() || !current(*change))
                throw std::runtime_error("Worker merge conflict: published file changed for " + edit.name);
            check_cancelled(cancelled);
        }
    };
    std::size_t written = 0;
    try {
        for (auto& edit : batch) {
            check_cancelled(cancelled);
            const bool synced = publish(edit.path, edit.create, edit.original, std::move(edit.contents), cancelled);
            ++written;
            if (!synced || incomplete_) throw PublicationUncertain{};
        }
        check_published();
        if (verify) {
            const Operation verification(verifying_);
            verify();
            check_published();
        }
    } catch (...) {
        // Roll back in reverse order, ignoring cancellation but never an identity or content mismatch.
        // 倒序回滚时忽略取消信号，但绝不忽略文件身份或内容不匹配。
        rolled_back_ = written != 0;
        std::string conflicts;
        while (written) {
            auto& edit = batch[--written];
            auto change = std::ranges::find(changes, edit.path, &Change::path);
            try {
                if (change == changes.end() || !current(*change)) throw PublicationUncertain{};
                if (edit.create) {
                    const bool synced = edit_file::remove_created(root_, edit.path, change->after, {});
                    changes.erase(change);
                    if (!synced) throw PublicationUncertain{};
                } else {
                    auto restored = edit_file::commit(root_, edit.path, change->after, edit.original.bytes, {});
                    change->after = {std::move(edit.original.bytes), restored};
                    if (!edit_file::synced(restored)) throw PublicationUncertain{};
                }
                if (on_restore_) on_restore_(edit.path);
            } catch (...) {
                conflicts += " " + edit.name;
            }
        }
        if (!conflicts.empty())
            throw std::runtime_error("Worker merge rollback conflict. Inspect these files before retrying:" + conflicts);
        throw;
    }
}

} // namespace mint（命名空间结束）
