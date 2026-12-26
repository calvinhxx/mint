#include "workspace/workspace.h"
#include "editing/edit_history.h"
#include "process/job_store.h"
#include "process/spill_store.h"
#include "core/cancellation.h"
#include "core/hash.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mint {
namespace fs = std::filesystem;

struct ReadHashEntry {
    std::uint64_t hash = 0;
    std::uint64_t touched = 0;
};

struct Workspace::State {
    explicit State(const fs::path& path) : root(fs::canonical(path)) {}
    const fs::path root;
    std::mutex mutex;
    std::optional<EditHistory> history;
    SpillStore spills;
    std::uint64_t read_seq = 0;
    std::map<std::string, ReadHashEntry> read_hashes;
#ifndef MINT_NO_SHELL
    JobStore jobs;
#endif
};

#ifndef MINT_NO_SHELL
JobStore& Workspace::jobs() const noexcept { return state_->jobs; }
#endif

WorkspaceCapabilities Workspace::capabilities() noexcept {
    WorkspaceCapabilities available{true, true};
#ifdef MINT_NO_SHELL
    available.shell = false;
#endif
    return available;
}

Workspace::Workspace(fs::path root) : state_(std::make_shared<State>(root)) {
    if (!fs::is_directory(root_path())) throw std::runtime_error("Workspace must be a directory");
}

const fs::path& Workspace::root_path() const noexcept { return state_->root; }

std::shared_ptr<Checkpoints> Workspace::enable_checkpoints() {
    const std::lock_guard lock(state_->mutex);
    if (!state_->history) {
        std::weak_ptr<State> weak = state_;
        // Invalidate cached read hashes whenever undo restores or removes a file on disk.
        // 撤销操作恢复或删除磁盘文件后，清除对应路径的已读哈希缓存。
        state_->history.emplace(state_->root, [weak](const fs::path& relative) {
            if (const auto state = weak.lock()) {
                const auto u8 = relative.generic_u8string();
                const std::string key(u8.begin(), u8.end());
                const std::lock_guard guard(state->mutex);
                state->read_hashes.erase(key);
            }
        });
    }
    return {state_, &*state_->history};
}

std::shared_ptr<EditHistory> Workspace::active_history() const {
    const std::lock_guard lock(state_->mutex);
    if (!state_->history) return {};
    return {state_, &*state_->history};
}

std::string Workspace::store_spill(std::string content, bool capped) const {
    const std::lock_guard lock(state_->mutex);
    return state_->spills.put(std::move(content), capped);
}

std::string Workspace::read_spill(const std::string& id, std::size_t offset, std::size_t limit,
                                  const std::function<bool()>& cancelled) const {
    check_cancelled(cancelled);
    const std::lock_guard lock(state_->mutex);
    return state_->spills.read(id, offset, limit);
}

void Workspace::clear_spills() const {
    const std::lock_guard lock(state_->mutex);
    state_->spills.clear();
}

void Workspace::record_read(const fs::path& relative, std::string_view contents) const {
    record_read_hash(relative, fnv1a_64(contents));
}

void Workspace::record_read_hash(const fs::path& relative, std::uint64_t hash) const {
    const auto u8 = relative.generic_u8string();
    const std::string key(u8.begin(), u8.end());
    if (key.empty()) return;
    const std::lock_guard lock(state_->mutex);
    if (!state_->read_hashes.contains(key) && state_->read_hashes.size() >= 512) {
        const auto oldest = std::min_element(state_->read_hashes.begin(), state_->read_hashes.end(),
                                             [](const auto& a, const auto& b) {
                                                 return a.second.touched < b.second.touched;
                                             });
        state_->read_hashes.erase(oldest);
    }
    state_->read_hashes[key] = ReadHashEntry{hash, ++state_->read_seq};
}

void Workspace::forget_read_hash(const fs::path& relative) const {
    const auto u8 = relative.generic_u8string();
    const std::string key(u8.begin(), u8.end());
    if (key.empty()) return;
    const std::lock_guard lock(state_->mutex);
    state_->read_hashes.erase(key);
}

std::optional<std::uint64_t> Workspace::last_read_hash(const fs::path& relative) const {
    const auto u8 = relative.generic_u8string();
    const std::string key(u8.begin(), u8.end());
    const std::lock_guard lock(state_->mutex);
    const auto it = state_->read_hashes.find(key);
    if (it == state_->read_hashes.end()) return std::nullopt;
    it->second.touched = ++state_->read_seq;
    return it->second.hash;
}

void Workspace::approve_command(const ApproveCommand& approve, const CommandApproval& request,
                                const std::function<bool()>& cancelled, const char* declined) const {
    const auto confirm = [&] {
        check_cancelled(cancelled);
        const bool accepted = approve(request);
        check_cancelled(cancelled);
        if (!accepted) throw std::runtime_error(declined);
    };
    if (const auto history = active_history()) history->approve_command(confirm);
    else confirm();
}

} // namespace mint（命名空间结束）
