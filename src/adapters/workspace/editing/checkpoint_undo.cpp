#include "edit_history.h"
#include "core/cancellation.h"

#include <algorithm>
#include <utility>

namespace mint {
namespace {

struct UndoLog {
    UndoProgress progress;
    const RecordUndo& record;
    bool selective;
    bool writing = false;

    void prepare(std::size_t slot, std::string_view token) {
        if (!record) return;
        if (selective) progress.slots.push_back(slot);
        if (token.empty()) progress.pending = {UndoIntent::Kind::Remove, {}};
        else progress.pending = {UndoIntent::Kind::Restore, std::string(token)};
        writing = true;
        record(progress);
        writing = false;
    }

    void finish(UndoReceipt receipt) {
        if (progress.pending.empty()) return;
        progress.pending = {};
        progress.completed.push_back(std::move(receipt));
        record(progress);
    }
};

std::string skipped_files(const std::vector<std::string>& paths) {
    if (paths.empty()) return {};
    std::string text = "Skipped conflicts (kept in checkpoint)\n";
    for (const auto& path : paths) text += "  " + path + "\n";
    return text;
}

} // namespace（匿名命名空间）

std::string EditHistory::undo(std::size_t id, const std::function<bool(std::string_view)>& approve,
                              const std::function<bool()>& cancelled, const RecordUndo& record,
                              const UndoOptions& options) {
    const Operation operation(busy_);
    if (active_ || !approve) throw std::runtime_error("Undo requires separate approval between questions.");
    if (history_.empty()) return "No checkpoints.\n";
    const auto target = std::ranges::find(history_, id ? id : history_.back().id, &Checkpoint::id);
    if (target == history_.end()) return "Checkpoint unavailable. Use /checkpoints.\n";
    auto& turn = *target;
    const auto newer = static_cast<std::size_t>(history_.end() - target - 1);

    const bool skip = options.skip_conflicts;
    const auto total = turn.files.size();
    auto slots = turn.select(options.paths);
    if (options.hunks) {
        if (options.paths.size() != 1 || slots.size() != 1)
            throw std::runtime_error("Specify exactly one file for hunk undo.");
        auto report = undo_hunks(turn, slots.front(), options, approve, cancelled, record);
        if (turn.files.empty()) history_.erase(target);
        return report;
    }
    const auto selected = slots.size();
    std::vector<std::string> skipped;
    const auto verify = [&] {
        std::erase_if(slots, [&](std::size_t slot) {
            check_cancelled(cancelled);
            const auto& file = turn.files[slot];
            const auto blocker = newer_checkpoint(turn.id, file);
            if (!blocker && current(file)) return false;
            const auto reason = blocker ? "newer checkpoint #" + std::to_string(blocker) : "changed or unavailable";
            const auto path = file.label() + "  [" + reason + "]";
            if (!skip) {
                auto hint = "Use /undo " + std::to_string(turn.id) + " --skip-conflicts";
                if (!options.paths.empty()) {
                    hint += " --";
                    for (auto index : slots) hint += " " + turn.files[index].label();
                }
                throw std::runtime_error("Undo blocked. " + path + ". No files were restored.\n" + hint);
            }
            skipped.push_back(path);
            return true;
        });
    };
    verify();
    if (slots.empty()) return skipped_files(skipped) + "No files to undo.\n";
    auto preview = turn.title();
    if (newer) preview += "Newer checkpoints will stay unchanged.\n";
    preview += "Will undo " + std::to_string(slots.size()) + " of " + std::to_string(total) + " files\n";
    for (auto it = slots.rbegin(); it != slots.rend(); ++it) {
        const auto& file = turn.files[*it];
        preview += (file.created ? "  Delete created file  " : "  Restore previous contents  ") + file.label() + "\n";
    }
    preview += skipped_files(skipped);
    preview += "Only the listed file operations will run. Chat history and shell effects stay unchanged.\n";
    if (!approve(preview)) return "Undo declined.\n";

    // Approval may narrow after another change. Never add a file omitted from the preview.
    // 审批后发生变更时只能缩小操作范围，不能加入预览中已排除的文件。
    verify();
    if (slots.empty()) return skipped_files(skipped) + "No files to undo.\n";
    UndoLog log{{turn.id, total}, record, skip || selected != total};
    log.progress.newer = newer;
    std::string stopped;
    for (auto it = slots.rbegin(); it != slots.rend(); ++it) {
        const auto slot = *it;
        const auto& file = turn.files[slot];
        const auto path = file.label();
        const bool remove = file.created;
        try {
            check_cancelled(cancelled);
            std::shared_ptr<const edit_file::Identity> restored;
            bool synced;
            try {
                if (remove) {
                    log.prepare(slot, {});
                    synced = edit_file::remove_created(root_, file.path, file.after, cancelled);
                } else {
                    std::function<void(std::string_view)> prepare;
                    if (record) prepare = [&](std::string_view token) { log.prepare(slot, token); };
                    restored = edit_file::commit(root_, file.path, file.expected(), file.before, cancelled, prepare);
                    synced = edit_file::synced(restored);
                    rebind(file, restored);
                }
            } catch (const Cancelled&) {
                throw;
            } catch (const std::runtime_error&) {
                // A late conflict may follow an intent. Never consume a failed journal write as a skip.
                // 登记操作后也可能发生冲突。日志写入失败时必须停止，不能按跳过处理。
                if (!skip || log.writing || current(file)) throw;
                log.finish({UndoReceipt::Kind::Skipped, {}});
                skipped.push_back(path);
                continue;
            }

            // Higher slots are retired first, preserving every unselected file's original order.
            // 优先移除下标较大的文件，保留所有未选中文件的原始顺序。
            if (on_restore_) on_restore_(file.path);
            turn.files.erase(turn.files.begin() + static_cast<std::ptrdiff_t>(slot));
            dirty_ = true;
            if (record) {
                if (remove) log.finish({UndoReceipt::Kind::Removed, {}});
                else if (restored) log.finish({UndoReceipt::Kind::Restored, edit_file::version(restored)});
                else log.finish({UndoReceipt::Kind::Unverified, {}});
            }
            if (!synced) {
                stopped = "Restored " + path + " but could not verify or sync publication. Stopped.\n";
                break;
            }
        } catch (const std::exception& error) {
            stopped = (turn.files.empty() ? "Final progress record failed for " : "Undo stopped at ") +
                      path + ". " + error.what() + "\n";
            break;
        }
    }

    if (!turn.files.empty()) {
        return stopped + skipped_files(skipped) + "Restored " + std::to_string(total - turn.files.size()) +
               "/" + std::to_string(selected) + " selected files. " + std::to_string(turn.files.size()) +
               " remaining in checkpoint #" + std::to_string(turn.id) + ". Use /checkpoints to see paths.\n";
    }
    auto message = "Undid checkpoint #" + std::to_string(turn.id) + ". Chat history kept.\n";
    history_.erase(target);
    return message + stopped;
}

} // namespace mint（命名空间结束）
