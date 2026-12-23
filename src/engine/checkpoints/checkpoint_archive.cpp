#include "checkpoints/checkpoint_archive.h"
#include "checkpoints/checkpoint_hunks.h"
#include "core/text.h"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace mint {
namespace {

[[noreturn]] void invalid() {
    throw std::runtime_error("Invalid or incompatible checkpoint archive.");
}

} // namespace（匿名命名空间）

bool CheckpointArchive::valid_path(std::string_view path) {
    if (path.size() > CheckpointArchive::max_path || !is_text(path) || unsafe_display(path) ||
        path.find_first_of("\r\n\t") != path.npos) return false;
    if constexpr (std::filesystem::path::preferred_separator == '\\')
        if (path.find_first_of("\\:") != path.npos) return false;
    for (;;) {
        if (path.empty() || path.front() == '.' || path.front() == '/') return false;
        const auto slash = path.find('/');
        if (slash == path.npos) return true;
        path.remove_prefix(slash + 1);
    }
}

bool ArchivedEdit::matches_expected(std::string_view bytes) const {
    return undone.empty() ? after == bytes : projected_text(before, after, undone, extended_hunks) == bytes;
}

void CheckpointArchive::validate_edit(const ArchivedEdit& edit, bool allow_reverted) {
    if (!valid_path(edit.path) || edit.version.size() > max_version ||
        std::ranges::any_of(edit.version, [](unsigned char c) { return c < 32 || c > 126; })) invalid();
    if (edit.before.size() > max_file || edit.after.size() > max_file ||
        !is_text(edit.before) || !is_text(edit.after)) invalid();
    if (edit.created ? (!edit.before.empty() || edit.linked) :
                       (!allow_reverted && edit.before == edit.after)) invalid();
    if (!edit.undone.empty()) {
        const auto changes = checkpoint_hunks(edit.before, edit.after, edit.extended_hunks);
        if (edit.created || allow_reverted || edit.undone.size() >= max_hunks ||
            edit.undone.size() >= changes.blocks.size() ||
            projected_text(edit.before, edit.after, edit.undone, changes).size() > max_file) invalid();
    }
}

void InterruptedTurn::validate() const {
    if (applied.size() > CheckpointArchive::max_files || commands > CheckpointArchive::max_commands) invalid();
    std::map<std::string_view, const ArchivedEdit*> files;
    std::size_t bytes = 0;
    for (const auto& edit : applied) {
        CheckpointArchive::validate_edit(edit, true);
        if (!files.emplace(edit.path, &edit).second || edit.version.empty()) invalid();
        bytes += edit.before.size() + edit.after.size();
        if (bytes > CheckpointArchive::max_bytes) invalid();
    }
    if (pending.path.empty()) return;
    CheckpointArchive::validate_edit(pending, true);
    if (pending.version.empty()) invalid();
    const auto it = files.find(pending.path);
    if (it != files.end()) {
        const auto& prior = *it->second;
        if (pending.before != prior.before || pending.created != prior.created || pending.linked != prior.linked)
            invalid();
        bytes -= prior.before.size() + prior.after.size();
    } else if (files.size() == CheckpointArchive::max_files) invalid();
    if (bytes + pending.before.size() + pending.after.size() > CheckpointArchive::max_bytes) invalid();
}

// Validate the entire chain before any archived path is used for filesystem access.
// 先校验整条记录链，再允许使用归档中的路径访问文件系统。
std::size_t CheckpointArchive::validate() const {
    if (turns.size() > CheckpointArchive::max_turns || !next_id ||
        next_id > std::numeric_limits<std::size_t>::max() / 2) invalid();
    std::size_t files = 0, bytes = 0, names = 0, last_id = 0;
    std::map<std::string_view, std::pair<std::size_t, const ArchivedEdit*>> latest;
    for (const auto& turn : turns) {
        if (turn.id <= last_id || turn.id >= next_id || turn.commands > max_commands ||
            turn.files.empty() || turn.files.size() > CheckpointArchive::max_files - files) invalid();
        files += turn.files.size();
        last_id = turn.id;
        for (const auto& edit : turn.files) {
            validate_edit(edit);
            names += edit.path.size() + edit.version.size();
            bytes += edit.before.size() + edit.after.size();
            if (bytes > CheckpointArchive::max_bytes) invalid();
            auto& previous = latest[edit.path];
            if (previous.first == turn.id || (edit.linked && (!previous.second || !previous.second->matches_expected(edit.before))))
                invalid();
            previous = {turn.id, &edit};
        }
    }
    return bytes + names;
}

} // namespace mint（命名空间结束）
