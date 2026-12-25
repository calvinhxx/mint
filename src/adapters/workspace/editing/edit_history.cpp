#include "edit_history.h"
#include "checkpoint_diff.h"
#include "checkpoints/checkpoint_hunks.h"
#include "files/paths.h"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace fs = std::filesystem;
using workspace_detail::utf8;
namespace {

constexpr auto max_turns = CheckpointArchive::max_turns;
constexpr auto max_files = CheckpointArchive::max_files;
constexpr auto max_bytes = CheckpointArchive::max_bytes;
constexpr std::size_t max_diff = 128 * 1024;
constexpr std::string_view clipped = "[diff truncated, use /checkpoints for all paths]\n";

std::string shell_notice(std::size_t commands) {
    if (!commands) return {};
    return "Shell approvals outside file recovery: " + std::to_string(commands) + ".\n";
}

} // namespace（匿名命名空间）

// Show a copyable selector even for a numeric filename or a path containing quotes.
// 即使文件名为纯数字或路径中带引号，也显示可直接复制的选择参数。
std::string EditHistory::Change::label() const {
    auto name = utf8(path);
    if (name.starts_with('-') || name.starts_with('+') || name.find_first_not_of("0123456789 ") == name.npos)
        name.insert(0, "./");
    if (name.find_first_of(" \"'\\") == name.npos) return name;
    std::string result = "\"";
    for (const char c : name) {
        if (c == '"') result += '"';
        result += c;
    }
    return result + '"';
}

edit_file::Snapshot EditHistory::Change::expected() const {
    return {projected_text(before, after.bytes, undone, extended_hunks), after.identity};
}

bool EditHistory::Change::matches(const edit_file::Snapshot& snapshot) const {
    return undone.empty() ? edit_file::same_version(after, snapshot) : edit_file::same_version(expected(), snapshot);
}

std::size_t EditHistory::Checkpoint::bytes() const {
    std::size_t total = 0;
    for (const auto& file : files) total += file.before.size() + file.after.bytes.size();
    return total;
}

std::string EditHistory::Checkpoint::title() const {
    return "Checkpoint #" + std::to_string(id) + "  " + std::to_string(files.size()) +
           (files.size() == 1 ? " file\n" : " files\n") + shell_notice(commands);
}

void EditHistory::begin_turn(EditJournal* journal) {
    const Operation operation(busy_);
    if (active_) throw std::logic_error("Checkpoint turn already active.");
    history_.emplace_back();
    active_ = true;
    journal_ = journal;
    incomplete_ = false;
    rolled_back_ = false;
}

void EditHistory::approve_command(const std::function<void()>& confirm) {
    // A verification command may be approved inside the batch. File edits remain locked throughout.
    // 批量合并期间可授权验收命令，文件编辑保持锁定。
    const Operation operation(verifying_ ? approving_ : busy_);
    if (journal_ && journal_->requires_resume())
        throw std::runtime_error("Resume the session before running a command.");
    if (active_ && history_.back().commands >= CheckpointArchive::max_commands)
        throw std::runtime_error("Shell approval limit reached for this turn.");
    confirm();
    if (active_) {
        auto& count = history_.back().commands;
        if (journal_) {
            try {
                journal_->command_approved(count + 1);
            } catch (...) {
                // Only a published approval belongs to the checkpoint. Never launch on a failed sync.
                // 仅已发布的审批计入检查点，同步失败时绝不启动命令。
                if (journal_->requires_resume()) ++count;
                throw;
            }
        }
        ++count;
    }
}

void EditHistory::check_edit(const fs::path& path, const edit_file::Snapshot& before, std::size_t size) const {
    if (!active_) throw std::logic_error("Start a checkpoint turn before editing.");
    if (journal_ && journal_->requires_resume()) throw std::runtime_error("Resume the session before editing.");
    if (incomplete_) throw std::runtime_error("A journal entry is unresolved. Stop editing until the next question.");
    if (rolled_back_) throw std::runtime_error("Merge rolled back. Start a new turn before editing.");
    const auto& turn = history_.back();
    std::size_t bytes = turn.bytes() + before.bytes.size() + size;
    bool added = true;
    for (const auto& file : turn.files) {
        if (file.path != path && !edit_file::same_target(file.after, before)) continue;
        if (!edit_file::same_version(file.after, before))
            throw std::runtime_error("File changed outside Mint or accessed by another name. Stop editing this file.");
        bytes -= file.after.bytes.size() + before.bytes.size();
        added = false;
        break;
    }
    if (bytes > max_bytes || (added && turn.files.size() >= max_files))
        throw std::runtime_error("Turn exceeds checkpoint capacity. Stop editing until the next question.");
}

void EditHistory::check_new_edit(const fs::path& path, std::size_t size) const {
    if (busy_) throw std::logic_error("Checkpoint operation already in progress.");
    if (!active_) throw std::logic_error("Start a checkpoint turn before editing.");
    if (journal_ && journal_->requires_resume()) throw std::runtime_error("Resume the session before editing.");
    if (incomplete_) throw std::runtime_error("A journal entry is unresolved. Stop editing until the next question.");
    if (rolled_back_) throw std::runtime_error("Merge rolled back. Start a new turn before editing.");
    const auto& turn = history_.back();
    for (const auto& file : turn.files) {
        if (file.path == path)
            throw std::runtime_error("File already exists in the current checkpoint turn.");
    }
    if (turn.bytes() + size > max_bytes || turn.files.size() >= max_files)
        throw std::runtime_error("Turn exceeds checkpoint capacity. Stop editing until the next question.");
}

bool EditHistory::commit(const fs::path& path, bool create, edit_file::Snapshot before,
                         std::string after, const std::function<void()>& confirm,
                         const std::function<bool()>& cancelled) {
    const Operation operation(busy_);
    check_edit(path, before, after.size());
    confirm();
    return publish(path, create, std::move(before), std::move(after), cancelled);
}

bool EditHistory::publish(const fs::path& path, bool create, edit_file::Snapshot before,
                          std::string after, const std::function<bool()>& cancelled) {
    auto& turn = history_.back();
    if (turn.files.empty()) turn.files.reserve(max_files);
    auto& files = turn.files;
    const auto found = std::find_if(files.begin(), files.end(), [&](const auto& file) { return file.path == path; });
    const auto slot = static_cast<std::size_t>(found - files.begin());
    const bool first = found == files.end();
    Change fresh{path, create, {}, {}};
    auto& change = first ? fresh : *found;
    if (first) {
        // Link only across uninterrupted ownership of the exact same file.
        // 只有文件版本连续且身份相同时才允许跨轮撤销。
        for (auto it = history_.rbegin() + 1; it != history_.rend(); ++it) {
            const auto previous = std::find_if(it->files.begin(), it->files.end(),
                                               [&](const auto& file) { return file.path == path; });
            if (previous == it->files.end()) continue;
            if (previous->matches(before)) change.previous = it->id;
            break;
        }
    }
    std::function<void(std::string_view)> prepare;
    if (journal_) prepare = [&](std::string_view token) {
        journal_->prepare({utf8(path), change.created, first ? before.bytes : change.before, after,
                           std::string(token), change.previous != 0}, slot, turn.commands);
        incomplete_ = true;
        dirty_ = true;
    };
    auto identity = edit_file::commit(root_, path, before, after, cancelled, prepare);
    change.after = {std::move(after), identity};
    if (first) {
        change.before = std::move(before.bytes);
        files.push_back(std::move(fresh));
    }
    dirty_ = true;
    if (!edit_file::synced(identity)) incomplete_ = true;
    else if (journal_) {
        try {
            journal_->applied(edit_file::version(identity));
            incomplete_ = false;
        } catch (const std::exception&) {
            // The write already succeeded. Preserve the intent and prevent a retry from replacing it.
            // 文件已成功写入，保留准备记录并阻止后续写入覆盖它。
        }
    }
    return edit_file::synced(identity);
}

std::size_t EditHistory::trim() {
    const auto original = history_.size();
    std::size_t files = 0, bytes = 0;
    for (const auto& item : history_) {
        files += item.files.size();
        bytes += item.bytes();
    }
    while (history_.size() > max_turns || files > max_files || bytes > max_bytes) {
        files -= history_.front().files.size();
        bytes -= history_.front().bytes();
        history_.pop_front();
    }
    return original - history_.size();
}

void EditHistory::rebind(const Change& change, std::shared_ptr<const edit_file::Identity> restored) {
    if (!change.previous) return;
    for (auto it = history_.rbegin() + 1; it != history_.rend(); ++it) {
        if (it->id != change.previous) continue;
        for (auto& file : it->files) {
            if (file.path == change.path && (file.undone.empty() ? file.after.bytes == change.before
                                                                 : file.expected().bytes == change.before)) {
                file.after.identity = std::move(restored);
                file.stored_version.clear();
                return;
            }
        }
    }
}

std::string EditHistory::finish_turn() {
    const Operation operation(busy_);
    completed_id_ = 0;
    if (!active_) throw std::logic_error("No active checkpoint turn.");
    active_ = false;
    journal_ = nullptr;
    auto& turn = history_.back();
    std::string report;
    if (incomplete_) report += "A file publication was interrupted. Further edits were paused for this turn.\n";
    std::erase_if(turn.files, [&](const Change& change) {
        if (change.created || change.before != change.after.bytes) return false;
        rebind(change, change.after.identity);
        return true;
    });
    if (turn.files.empty()) {
        report += shell_notice(turn.commands);
        history_.pop_back();
        return report;
    }
    turn.id = next_id_++;
    completed_id_ = turn.id;
    // Evict only after net-zero edits have been removed and their previous handles rebound.
    // 先移除本轮已抵消的编辑并重新绑定旧版本，再按最终净变更淘汰历史。
    if (const auto expired = trim())
        report = "Expired older checkpoints: " + std::to_string(expired) + ".\n" + report;
    report += turn.title();
    for (const auto& file : turn.files)
        if (!file.after.identity) report += "Cannot verify undo identity for " + utf8(file.path) + "\n";
    return report + "  /diff  /undo  /checkpoints\n";
}

void EditHistory::clear() {
    const Operation operation(busy_);
    history_.clear();
    journal_ = nullptr;
    active_ = false;
    dirty_ = false;
    next_id_ = 1;
}

CheckpointArchive EditHistory::archive() const {
    if (active_ || busy_) throw std::logic_error("Cannot save an unfinished checkpoint.");
    CheckpointArchive result;
    result.next_id = next_id_;
    for (const auto& turn : history_) {
        auto& item = result.turns.emplace_back();
        item.id = turn.id;
        item.commands = turn.commands;
        for (const auto& file : turn.files) {
            const auto& identity = file.after.identity;
            item.files.push_back({utf8(file.path), file.created, file.before, file.after.bytes,
                                  identity ? edit_file::version(identity) : file.stored_version,
                                  file.previous != 0 && file.previous >= history_.front().id, file.undone,
                                  file.extended_hunks});
        }
    }
    return result;
}

void EditHistory::restore(CheckpointArchive archive) {
    const Operation operation(busy_);
    if (active_) throw std::logic_error("Cannot restore while editing.");
    archive.validate();
    std::deque<Checkpoint> next;
    std::map<fs::path, std::size_t> latest;
    for (auto& turn : archive.turns) {
        auto& item = next.emplace_back();
        item.id = turn.id;
        item.commands = turn.commands;
        for (auto& file : turn.files) {
            const fs::path path(std::u8string(file.path.begin(), file.path.end()));
            auto& previous = latest[path];
            item.files.push_back({path, file.created, std::move(file.before), {std::move(file.after), {}},
                                  file.linked ? previous : 0, std::move(file.version), std::move(file.undone),
                                  file.extended_hunks});
            previous = item.id;
        }
    }
    // Only the newest version of each path can be live. Older ones bind on a verified stacked undo.
    // 每个路径只有最后一个版本可能仍在磁盘上。更早的版本只在连续撤销验证通过后重新绑定。
    for (auto& turn : next) {
        for (auto& file : turn.files) {
            if (latest.at(file.path) != turn.id) continue;
            if (file.stored_version.empty()) continue;
            try {
                auto current = edit_file::read(root_, file.path, false);
                if (edit_file::matches_version(file.stored_version, current.identity) &&
                    (file.undone.empty() ? current.bytes == file.after.bytes : current.bytes == file.expected().bytes)) {
                    file.after.identity = std::move(current.identity);
                }
            } catch (const std::runtime_error&) {
                // Retain the recorded diff, with no live handle that could authorize a restore.
                // 保留历史差异，不绑定可用于恢复的文件句柄。
            }
        }
    }
    history_.swap(next);
    next_id_ = archive.next_id;
    dirty_ = false;
}

std::vector<std::size_t> EditHistory::Checkpoint::select(const std::vector<std::string>& paths) const {
    if (paths.size() > max_files) throw std::runtime_error("Too many checkpoint paths.");
    std::set<std::string_view> wanted;
    for (const auto& path : paths) {
        if (!CheckpointArchive::valid_path(path) || !wanted.insert(path).second)
            throw std::runtime_error("Use distinct workspace-relative checkpoint paths.");
    }
    std::vector<std::size_t> slots;
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (paths.empty() || wanted.erase(utf8(files[i].path))) slots.push_back(i);
    }
    if (!wanted.empty())
        throw std::runtime_error("Path not in checkpoint #" + std::to_string(id) + ": " +
                                 std::string(*wanted.begin()) + ". Use /checkpoints.");
    return slots;
}

std::size_t EditHistory::newer_checkpoint(std::size_t id, const Change& change) const {
    if (history_.back().id == id) return 0;
    const auto path = utf8(change.path);
    // Even an unlinked or conflicted newer edit reserves its path until it has been undone.
    // 即使较新的变更没有连续版本关联或存在冲突，撤销前仍须保留它的路径。
    for (auto it = history_.rbegin(); it != history_.rend() && it->id > id; ++it)
        for (const auto& later : it->files)
            if (CheckpointArchive::paths_overlap(path, utf8(later.path))) return it->id;
    return 0;
}

bool EditHistory::current(const Change& file) const {
    if (!file.after.identity) return false;
    try {
        return file.matches(edit_file::read(root_, file.path, false));
    } catch (const std::runtime_error&) {
        // A missing, unreadable or linked target must not be overwritten.
        // 不得覆盖已丢失、不可读或带有链接的目标。
        return false;
    }
}

std::string EditHistory::list() const {
    if (history_.empty()) return "No checkpoints.\n";
    std::string text;
    for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
        text += it->title();
        for (const auto& file : it->files) {
            text += (file.created ? "  A  " : "  M  ") + file.label();
            if (const auto newer = newer_checkpoint(it->id, file))
                text += "  [newer checkpoint #" + std::to_string(newer) + "]";
            else if (!current(file)) text += "  [changed or unavailable]";
            text += '\n';
        }
    }
    return text;
}

std::string EditHistory::diff(std::size_t id, const std::vector<std::string>& paths) const {
    if (history_.empty()) return "No checkpoints.\n";
    for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
        if (id && it->id != id) continue;
        const auto slots = it->select(paths);
        auto text = it->title();
        if (!paths.empty())
            text += "Selected " + std::to_string(slots.size()) + " of " + std::to_string(it->files.size()) + "\n";
        text += "Recorded Mint edits only. Later changes are excluded.\n";
        for (const auto slot : slots) {
            const auto& file = it->files[slot];
            auto patch = checkpoint_diff(utf8(file.path), file.created, file.before, file.after.bytes,
                                         file.undone, true, file.extended_hunks);
            if (!file.after.identity && file.stored_version.empty())
                patch = "[publication unverified, review only]\n" + patch;
            if (text.size() + patch.size() + clipped.size() > max_diff)
                return text + std::string(clipped);
            text += patch;
        }
        return text;
    }
    return "Checkpoint unavailable. Use /checkpoints.\n";
}

} // namespace mint（命名空间结束）
