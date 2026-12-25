#include "workspace/worker_drafts.h"
#include "worker_merge.h"
#include "files/paths.h"
#include "files/text_file.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <algorithm>
#include <stdexcept>

namespace mint {
namespace {

std::string key(std::string_view path) {
    if (path.empty() || path.size() > 1024 || !is_text(path) || unsafe_display(path) ||
        path.find_first_of("\t\r\n") != path.npos)
        throw std::runtime_error("Invalid worker path.");
    const std::filesystem::path name(std::u8string(path.begin(), path.end()));
    if (name.has_root_path() || name.filename().empty() || name.filename() == "." ||
        std::ranges::find(name, "..") != name.end())
        throw std::runtime_error("Use a relative workspace file.");
    return workspace_detail::utf8(name.lexically_normal());
}

} // namespace（匿名命名空间）

std::string WorkerDrafts::view(const File& file, std::size_t id, bool create) const {
    const std::lock_guard lock(mutex_);
    if (create) {
        if (!file.base.create || file.versions.contains(id)) throw std::runtime_error("File already exists.");
        return {};
    }
    if (auto it = file.versions.find(id); it != file.versions.end()) return it->second;
    if (file.base.create) throw std::runtime_error("File does not exist in this worker's workspace.");
    return file.base.before;
}

WorkerDrafts::File& WorkerDrafts::load(const std::string& path, bool create, const Cancelled& cancelled) {
    check_cancelled(cancelled);
    const auto name = key(path);
    {
        const std::lock_guard lock(mutex_);
        if (auto it = files_.find(name); it != files_.end()) return it->second;
    }
    // Perform disk I/O, matching and diff generation outside the lock. Map nodes live for the whole turn.
    // 磁盘读取、匹配和差异计算都在锁外完成。映射节点在整轮执行期间保持有效。
    auto base = workspace_.worker_file(name, create, cancelled);
    const std::lock_guard lock(mutex_);
    if (auto it = files_.find(name); it != files_.end()) return it->second;
    if (files_.size() >= 128) throw std::runtime_error("Worker snapshot file limit reached.");
    if (base.before.size() > CheckpointArchive::max_bytes - bytes_)
        throw std::runtime_error("Worker snapshot exceeds 32 MiB.");
    std::string{}.swap(base.after);
    auto& file = files_.emplace(name, File{std::move(base), {}}).first->second;
    bytes_ += file.base.before.size();
    return file;
}

std::string WorkerDrafts::read(std::size_t id, const std::string& path, std::size_t offset,
                              std::size_t limit, const Cancelled& cancelled) {
    return workspace_detail::numbered_lines(view(load(path, false, cancelled), id), offset, limit, cancelled);
}

std::string WorkerDrafts::replace(File& file, std::size_t id, EditPlan plan) {
    const std::lock_guard lock(mutex_);
    const auto it = file.versions.find(id);
    const auto previous = it == file.versions.end() ? 0 : it->second.size();
    const auto updated = bytes_ - previous + plan.contents.size();
    if (plan.contents.size() > CheckpointArchive::max_file || updated > CheckpointArchive::max_bytes)
        throw std::runtime_error("Worker draft exceeds the 4 MiB file or 32 MiB shared limit.");
    file.versions.insert_or_assign(id, std::move(plan.contents));
    bytes_ = updated;
    return "Staged privately. The parent will merge and request approval on submission.";
}

std::string WorkerDrafts::stage(std::size_t id, const EditRequest& request, const Cancelled& cancelled) {
    auto& file = load(request.path, !request.old_text, cancelled);
    return replace(file, id, plan_edit(request, view(file, id, !request.old_text)));
}

std::string WorkerDrafts::stage(std::size_t id, const MultiEditRequest& request, const Cancelled& cancelled) {
    auto& file = load(request.path, false, cancelled);
    return replace(file, id, plan_multi_edit(request, view(file, id)));
}

bool WorkerDrafts::created(std::size_t id, std::string_view path) const {
    const std::lock_guard lock(mutex_);
    try {
        const auto it = files_.find(key(path));
        return it != files_.end() && it->second.base.create && it->second.versions.contains(id);
    } catch (const std::runtime_error&) {
        return false;
    }
}

std::vector<std::string> WorkerDrafts::paths(std::size_t id) const {
    const std::lock_guard lock(mutex_);
    std::vector<std::string> paths;
    for (const auto& [path, file] : files_) {
        const auto it = file.versions.find(id);
        if (it != file.versions.end() && (file.base.create || it->second != file.base.before))
            paths.push_back(path);
    }
    return paths;
}

std::vector<WorkerFile> WorkerDrafts::merge(const Cancelled& cancelled) const {
    // All workers have joined. Never enter a host cancellation or approval callback under the draft lock.
    // 所有子代理都已结束。不要在持有草稿锁时调用宿主取消或审批回调。
    std::vector<WorkerFile> merged;
    for (const auto& [path, file] : files_) {
        check_cancelled(cancelled);
        std::vector<std::string> variants;
        for (const auto& [id, text] : file.versions) {
            if (!file.base.create && text == file.base.before) continue;
            if (std::ranges::find(variants, text) == variants.end()) variants.push_back(text);
        }
        if (variants.empty()) continue;
        if (file.base.create && variants.size() > 1)
            throw std::runtime_error("Worker merge conflict in " + path + " (different new files).");
        auto& target = merged.emplace_back(file.base);
        try {
            target.after = variants.size() == 1 ? std::move(variants.front())
                : merge_worker_text(target.before, variants, cancelled);
        } catch (const Cancelled&) {
            throw;
        } catch (const std::runtime_error& error) {
            throw std::runtime_error("Worker merge conflict in " + path + ". " + error.what());
        }
    }
    return merged;
}

} // namespace mint（命名空间结束）
