#include "edit_history.h"
#include "checkpoints/checkpoint_hunks.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

// A staged identity is useful only before a publication receipt exists. Never adopt a later version.
// 暂存身份只适用于缺少发布回执的窗口，不能将用户后续修改的版本登记为本轮写入。
void reconcile(const std::filesystem::path& root, InterruptedTurn& turn) {
    auto& edit = turn.pending;
    if (edit.path.empty()) return;
    const std::filesystem::path path(std::u8string(edit.path.begin(), edit.path.end()));
    auto& files = turn.applied;
    const auto prior = std::find_if(files.begin(), files.end(),
                                    [&](const auto& file) { return file.path == edit.path; });
    try {
        const auto current = edit_file::read(root, path, false);
        if (current.bytes == edit.after && edit_file::matches_staged(edit.version, current.identity)) {
            edit.version = edit_file::version(current.identity);
            if (prior == files.end()) files.push_back(std::move(edit));
            else *prior = std::move(edit);
            return;
        }
        if (!edit.created && current.bytes == edit.before) return;
    } catch (const std::runtime_error&) {
        if (edit.created && prior == files.end()) {
            try {
                edit_file::read(root, path, true);
                return;
            } catch (const std::runtime_error&) {
                // The target is neither verifiable nor demonstrably absent.
                // 无法验证文件身份，也不能证明目标不存在。
            }
        }
    }
    // Keep the last confirmed write or an unbound preimage for review. Neither can overwrite a conflict.
    // 保留最近已确认的写入或无法绑定的原文供检查，冲突时两者均不能用于覆盖文件。
    if (prior == files.end()) {
        edit.version.clear();
        files.push_back(std::move(edit));
    }
}

// Only the single operation without a receipt needs a filesystem check.
// 只有最后一项尚未记录回执的操作需要检查磁盘状态。
bool finished_undo(const std::filesystem::path& root, const ArchivedEdit& file,
                   const UndoIntent& pending, std::string& restored) {
    const std::filesystem::path path(std::u8string(file.path.begin(), file.path.end()));
    try {
        if (file.created) {
            edit_file::read(root, path, true);
            return true;
        }
        const auto current = edit_file::read(root, path, false);
        if (current.bytes != file.before || !edit_file::matches_staged(pending.token, current.identity)) return false;
        restored = edit_file::version(current.identity);
        return true;
    } catch (const std::runtime_error&) {
        // Leave the original expected version intact. Restore will block any changed or inaccessible path.
        // 保留原先的预期版本，重新加载时会阻止撤销已变动或无法访问的路径。
        return false;
    }
}

void retire(CheckpointArchive& archive, std::size_t index, std::size_t slot, std::string version) {
    auto& files = archive.turns[index].files;
    const auto& edit = files.at(slot);
    if (edit.linked) {
        // Never bind an older checkpoint to the user's current version after an interrupted undo.
        // 撤销中断后，不能用用户当前的文件版本重新绑定更早的检查点。
        for (auto i = index; i > 0; --i) {
            auto& earlier = archive.turns[i - 1].files;
            const auto prior = std::ranges::find(earlier, edit.path, &ArchivedEdit::path);
            if (prior == earlier.end()) continue;
            prior->version = std::move(version);
            break;
        }
    }
    files.erase(files.begin() + static_cast<std::ptrdiff_t>(slot));
}

// A patch is one publication. A pending patch needs both the staged file and its output checksum.
// 多块撤销一次性发布。尚无回执时必须同时匹配暂存文件身份和输出校验值。
void reconcile_hunks(const std::filesystem::path& root, CheckpointArchive& archive, std::size_t index,
                     const UndoProgress& progress, const UndoTarget& target) {
    auto& file = archive.turns[index].files.at(target.hunk_slot);
    std::string version;
    if (progress.pending.empty()) {
        version = progress.completed.front().version;
        if (version == "unverified") version.clear();
    } else {
        try {
            const std::filesystem::path path(std::u8string(file.path.begin(), file.path.end()));
            const auto live = edit_file::read(root, path, false);
            if (!edit_file::matches_staged(progress.pending.token, live.identity) ||
                hunk_checksum(live.bytes) != progress.hunk_checksum) return;
            version = edit_file::version(live.identity);
        } catch (const std::runtime_error&) {
            return;
        }
    }
    file.undone.insert(file.undone.end(), progress.hunks.begin(), progress.hunks.end());
    std::ranges::sort(file.undone);
    if (file.linked && hunk_checksum(projected_text(file.before, file.after, file.undone, file.extended_hunks))
                       != progress.hunk_checksum)
        file.linked = false;
    if (progress.hunks == target.available_hunks)
        retire(archive, index, target.hunk_slot, std::move(version));
    else file.version = std::move(version);
}

void trim_archive(CheckpointArchive& archive) {
    std::size_t files = 0, bytes = 0;
    for (auto it = archive.turns.rbegin(); it != archive.turns.rend(); ++it) {
        files += it->files.size();
        for (const auto& edit : it->files) bytes += edit.before.size() + edit.after.size();
        const auto count = static_cast<std::size_t>(it - archive.turns.rbegin()) + 1;
        if (count <= CheckpointArchive::max_turns && files <= CheckpointArchive::max_files &&
            bytes <= CheckpointArchive::max_bytes) continue;
        archive.turns.erase(archive.turns.begin(), it.base());
        break;
    }
    // A previous version may have expired together with its owning group.
    // 拥有上一版本的检查点可能已整组过期。
    std::vector<std::string_view> seen;
    for (auto& item : archive.turns) {
        for (auto& edit : item.files) {
            if (std::find(seen.begin(), seen.end(), edit.path) == seen.end()) edit.linked = false;
            seen.push_back(edit.path);
        }
    }
}

} // namespace（匿名命名空间）

CheckpointArchive EditHistory::recover(CheckpointArchive previous, InterruptedTurn turn) const {
    previous.validate();
    turn.validate();
    reconcile(root_, turn);

    ArchivedCheckpoint recovered{previous.next_id, turn.commands, {}};
    for (auto& edit : turn.applied) {
        const bool reverted = !edit.created && edit.before == edit.after;
        if (edit.linked) {
            ArchivedEdit* earlier = nullptr;
            for (auto it = previous.turns.rbegin(); it != previous.turns.rend() && !earlier; ++it)
                for (auto& file : it->files)
                    if (file.path == edit.path) earlier = &file;
            if (!earlier || !earlier->matches_expected(edit.before)) throw std::runtime_error("Broken checkpoint journal link.");
            if (reverted) earlier->version = edit.version;
        }
        edit.extended_hunks = true;
        if (!reverted) recovered.files.push_back(std::move(edit));
    }
    if (!recovered.files.empty()) {
        previous.turns.push_back(std::move(recovered));
        ++previous.next_id;
        trim_archive(previous);
    }
    previous.validate();
    return previous;
}

CheckpointArchive EditHistory::recover_undo(CheckpointArchive archive, const UndoProgress& progress) const {
    archive.validate();
    const auto target = archive.undo_target(progress.newer, progress.hunks.empty() ? CheckpointArchive::max_files
                                                                                  : progress.slot(0));
    progress.validate_against(target);
    const auto index = archive.turns.size() - 1 - progress.newer;
    auto& turn = archive.turns[index];
    if (!progress.hunks.empty()) {
        reconcile_hunks(root_, archive, index, progress, target);
        if (turn.files.empty()) archive.turns.erase(archive.turns.begin() + static_cast<std::ptrdiff_t>(index));
        archive.validate();
        return archive;
    }
    // Indices descend, so removing a completed file never moves a later target.
    // 按下标降序移除已撤销的文件，后续目标的位置不会改变。
    for (std::size_t i = 0; i < progress.completed.size(); ++i) {
        const auto& receipt = progress.completed[i];
        if (receipt.kind == UndoReceipt::Kind::Skipped) continue;
        auto version = receipt.kind == UndoReceipt::Kind::Restored ? receipt.version : std::string{};
        retire(archive, index, progress.slot(i), std::move(version));
    }
    if (!progress.pending.empty()) {
        std::string version;
        const auto slot = progress.slot(progress.completed.size());
        if (finished_undo(root_, turn.files.at(slot), progress.pending, version))
            retire(archive, index, slot, std::move(version));
    }
    if (turn.files.empty()) archive.turns.erase(archive.turns.begin() + static_cast<std::ptrdiff_t>(index));
    archive.validate();
    return archive;
}

} // namespace mint（命名空间结束）
