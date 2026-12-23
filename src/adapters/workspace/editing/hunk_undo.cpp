#include "edit_history.h"
#include "checkpoint_diff.h"
#include "core/cancellation.h"
#include "checkpoints/checkpoint_hunks.h"
#include "hunk_merge.h"
#include "files/paths.h"
#include "files/text_file.h"

#include <algorithm>
#include <stdexcept>

namespace mint {

std::string EditHistory::undo_hunks(Checkpoint& turn, std::size_t slot, const UndoOptions& options,
                                    const std::function<bool(std::string_view)>& approve,
                                    const std::function<bool()>& cancelled, const RecordUndo& record) {
    auto& file = turn.files[slot];
    if (file.created) return "Created files require whole-file undo. No changes made.\n";
    if (const auto newer = newer_checkpoint(turn.id, file))
        return "Undo blocked. " + file.label() + "  [newer checkpoint #" + std::to_string(newer) + "]\n";

    check_cancelled(cancelled);
    const auto live = edit_file::read(root_, file.path, false);
    const auto version = file.after.identity ? edit_file::version(file.after.identity) : file.stored_version;
    if (!edit_file::matches_edited(version, live.identity, file.after.identity != nullptr) ||
        !workspace_detail::valid_file_text(live.bytes, cancelled))
        return "Hunk undo blocked. File identity, permissions or text cannot be verified.\n";

    const auto plan = plan_hunk_undo(file.before, file.after.bytes, file.undone, live.bytes,
                                     *options.hunks, cancelled, file.extended_hunks);
    // A timestamp change before preview is harmless after identity and projected text checks.
    // 预览前只变动时间戳时，文件身份和投影文本通过核验即可继续。
    std::string skipped;
    for (const auto id : plan.skipped)
        skipped += "Skipped Hunk #" + std::to_string(id) + " (overlapping or ambiguous edit).\n";
    if (plan.selected.empty()) return skipped + "No hunks to undo.\n";
    const auto patch = checkpoint_diff(workspace_detail::utf8(file.path), false, file.before, file.after.bytes,
                                       plan.omitted, true, file.extended_hunks, &plan.changes);
    if (patch.ends_with("[diff hidden: unsupported control characters]\n"))
        throw std::runtime_error("Cannot safely display this change. File left untouched.");
    if (!patch.starts_with("--- ") || patch.ends_with("[diff truncated]\n"))
        throw std::runtime_error("Cannot preview the full selection. Try fewer or smaller hunks.");
    const auto preview = turn.title() + "Undo the following recorded changes in " + file.label() +
                         " (remove + lines, restore - lines).\n" + patch + skipped;
    if (!approve(preview)) return "Undo declined.\n";
    check_cancelled(cancelled);

    // Publish a single replacement against the exact previewed snapshot, including all later user text.
    // 相对预览时的精确快照一次性发布替换结果，保留所有未选中的用户内容。
    UndoProgress progress{turn.id, turn.files.size()};
    progress.newer = static_cast<std::size_t>(std::count_if(history_.begin(), history_.end(),
        [&](const auto& other) { return other.id > turn.id; }));
    progress.slots = {slot};
    progress.hunks = plan.selected;
    progress.hunk_checksum = hunk_checksum(plan.result);
    std::function<void(std::string_view)> prepare;
    bool prepared = false;
    if (record) prepare = [&](std::string_view token) {
        progress.pending = {UndoIntent::Kind::PatchHunks, std::string(token)};
        record(progress);
        prepared = true;
    };
    auto done = file.undone;
    done.insert(done.end(), plan.selected.begin(), plan.selected.end());
    std::ranges::sort(done);
    std::shared_ptr<const edit_file::Identity> identity;
    try {
        identity = edit_file::commit(root_, file.path, live, plan.result, cancelled, prepare);
    } catch (const Cancelled&) {
        throw;
    } catch (const std::exception& error) {
        // Let the runtime clear a durable intent if the final check fails before publication.
        // 发布前最终校验失败时，让运行时清除已持久化的操作意图。
        if (!prepared) throw;
        return std::string("Hunk undo stopped before publication. ") + error.what() + "\n";
    }
    dirty_ = true;
    if (on_restore_) on_restore_(file.path);
    if (plan.complete) {
        if (!plan.external) rebind(file, identity);
        turn.files.erase(turn.files.begin() + static_cast<std::ptrdiff_t>(slot));
    } else {
        file.undone = std::move(done);
        file.after.identity = identity;
        file.stored_version.clear();
        if (plan.external) file.previous = 0;
    }

    auto report = skipped + "Undid " + std::to_string(plan.selected.size()) +
                  (plan.selected.size() == 1 ? " hunk" : " hunks") + " in checkpoint #" +
                  std::to_string(turn.id) + ".\n";
    if (record) {
        try {
            progress.pending = {};
            const auto receipt = identity && !(plan.complete && plan.external) ? edit_file::version(identity) : "unverified";
            progress.completed.push_back({UndoReceipt::Kind::PatchedHunks, receipt});
            record(progress);
        } catch (const std::exception& error) {
            report += std::string("Hunk progress record failed. ") + error.what() + "\n";
        }
    }
    if (!edit_file::synced(identity)) report += "Could not verify or sync publication. Do not retry.\n";
    return report;
}

} // namespace mint（命名空间结束）
