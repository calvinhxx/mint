#include "checkpoints/checkpoint_archive.h"
#include "checkpoints/checkpoint_hunks.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

[[noreturn]] void invalid() {
    throw std::runtime_error("Invalid or inconsistent undo progress.");
}

bool valid_token(std::string_view text) {
    return !text.empty() && text.size() <= CheckpointArchive::max_version &&
           std::ranges::all_of(text, [](unsigned char c) { return c > 32 && c < 127; });
}

bool valid_wire_with_prefix(std::string_view text, std::string_view prefix) {
    return text.starts_with(prefix) && text.size() <= CheckpointArchive::max_version &&
           valid_token(text.substr(prefix.size()));
}

} // namespace（匿名命名空间）

UndoIntent UndoIntent::parse(std::string_view wire) {
    if (wire.empty()) return {};
    if (wire == "remove") return {Kind::Remove, {}};
    if (valid_wire_with_prefix(wire, UndoProgress::restore))
        return {Kind::Restore, std::string(wire.substr(UndoProgress::restore.size()))};
    if (valid_wire_with_prefix(wire, UndoProgress::patch))
        return {Kind::PatchHunks, std::string(wire.substr(UndoProgress::patch.size()))};
    invalid();
}

std::string UndoIntent::format() const {
    switch (kind) {
    case Kind::None: return {};
    case Kind::Remove: return "remove";
    case Kind::Restore: return std::string(UndoProgress::restore) + token;
    case Kind::PatchHunks: return std::string(UndoProgress::patch) + token;
    }
    invalid();
}

UndoReceipt UndoReceipt::parse(std::string_view wire) {
    if (wire == "removed") return {Kind::Removed, {}};
    if (wire == "skipped") return {Kind::Skipped, {}};
    if (wire == "unverified") return {Kind::Unverified, {}};
    if (valid_wire_with_prefix(wire, UndoProgress::restored))
        return {Kind::Restored, std::string(wire.substr(UndoProgress::restored.size()))};
    if (valid_wire_with_prefix(wire, UndoProgress::patched))
        return {Kind::PatchedHunks, std::string(wire.substr(UndoProgress::patched.size()))};
    invalid();
}

std::string UndoReceipt::format() const {
    switch (kind) {
    case Kind::Removed: return "removed";
    case Kind::Skipped: return "skipped";
    case Kind::Unverified: return "unverified";
    case Kind::Restored: return std::string(UndoProgress::restored) + version;
    case Kind::PatchedHunks: return std::string(UndoProgress::patched) + version;
    }
    invalid();
}

RecoveredUndo CheckpointArchive::recovered_undo(const UndoProgress& progress) const {
    RecoveredUndo result{.checkpoint = progress.checkpoint, .total = progress.total,
                         .selective = !progress.slots.empty(), .hunks = progress.hunks.size()};
    const auto turn = std::ranges::find(turns, progress.checkpoint, &ArchivedCheckpoint::id);
    if (turn != turns.end()) result.remaining = turn->files.size();
    // A removed file completed its undo. A surviving file carries the applied hunk IDs.
    // 文件移出检查点表示撤销已完成，仍保留的文件则通过变更块编号确认进度。
    result.hunks_applied = result.hunks != 0;
    if (result.hunks && turn != turns.end() && result.remaining == result.total)
        result.hunks_applied = std::ranges::includes(turn->files.at(progress.slot(0)).undone, progress.hunks);
    return result;
}

bool CheckpointArchive::paths_overlap(std::string_view left, std::string_view right) {
    if (left.size() > right.size()) std::swap(left, right);
    return right.starts_with(left) && (left.size() == right.size() || right[left.size()] == '/');
}

std::vector<std::size_t> ArchivedEdit::remaining_hunks() const {
    if (created || version.empty()) return {};
    const auto changes = checkpoint_hunks(before, after, extended_hunks);
    if (changes.truncated) return {};
    std::vector<std::size_t> ids;
    for (std::size_t id = 1; id <= changes.blocks.size(); ++id)
        if (!std::ranges::binary_search(undone, id)) ids.push_back(id);
    return ids;
}

UndoTarget CheckpointArchive::undo_target(std::size_t newer, std::size_t hunk_slot) const {
    if (newer >= turns.size()) invalid();
    const auto index = turns.size() - 1 - newer;
    const auto& turn = turns[index];
    UndoTarget result{turn.id, newer, {}};
    for (const auto& file : turn.files) {
        auto action = file.created ? UndoTarget::Action::Remove : UndoTarget::Action::Restore;
        for (auto i = index + 1; i < turns.size(); ++i) {
            if (std::ranges::any_of(turns[i].files, [&](const auto& later) {
                    return paths_overlap(file.path, later.path);
                })) {
                action = UndoTarget::Action::Blocked;
                break;
            }
        }
        result.actions.push_back(action);
    }
    if (hunk_slot != max_files) {
        if (hunk_slot >= turn.files.size() || result.actions[hunk_slot] != UndoTarget::Action::Restore) invalid();
        result.hunk_slot = hunk_slot;
        result.available_hunks = turn.files[hunk_slot].remaining_hunks();
        if (result.available_hunks.empty()) invalid();
    }
    return result;
}

std::size_t UndoProgress::slot(std::size_t step) const {
    if (step >= total || (!slots.empty() && step >= slots.size())) invalid();
    return slots.empty() ? total - 1 - step : slots[step];
}

void UndoProgress::validate() const {
    if (!checkpoint || newer >= CheckpointArchive::max_turns || !total ||
        total > CheckpointArchive::max_files || completed.size() > total ||
        (completed.empty() && pending.empty())) invalid();
    if (!slots.empty()) {
        if (slots.size() != completed.size() + (pending.empty() ? 0u : 1u)) invalid();
        auto limit = total;
        for (const auto index : slots) {
            if (index >= limit) invalid();
            limit = index;
        }
    }
    if (!hunks.empty()) {
        if (slots.size() != 1 || hunks.size() > CheckpointArchive::max_hunks) invalid();
        if (!pending.empty()) {
            if (pending.kind != UndoIntent::Kind::PatchHunks ||
                !valid_wire_with_prefix(pending.format(), patch)) invalid();
        } else {
            if (completed.empty() || completed.front().kind != UndoReceipt::Kind::PatchedHunks ||
                !valid_wire_with_prefix(completed.front().format(), patched)) invalid();
        }
        std::size_t last = 0;
        for (const auto id : hunks) {
            if (id <= last || id > CheckpointArchive::max_hunks) invalid();
            last = id;
        }
        return;
    }
    if (hunk_checksum) invalid();
    if (!pending.empty()) {
        if (completed.size() == total) invalid();
        if (pending.kind == UndoIntent::Kind::Restore) {
            if (!valid_wire_with_prefix(pending.format(), restore)) invalid();
        } else if (pending.kind != UndoIntent::Kind::Remove || !pending.token.empty()) {
            invalid();
        }
    }
    for (const auto& receipt : completed) {
        switch (receipt.kind) {
        case UndoReceipt::Kind::Removed:
        case UndoReceipt::Kind::Unverified:
            if (!receipt.version.empty()) invalid();
            break;
        case UndoReceipt::Kind::Skipped:
            if (slots.empty() || !receipt.version.empty()) invalid();
            break;
        case UndoReceipt::Kind::Restored:
            if (!valid_wire_with_prefix(receipt.format(), restored)) invalid();
            break;
        case UndoReceipt::Kind::PatchedHunks:
            invalid();
        }
    }
}

void UndoProgress::validate_against(const UndoTarget& target) const {
    validate();
    if (target.checkpoint != checkpoint || target.newer != newer || target.actions.size() != total) invalid();
    if (!hunks.empty()) {
        if (slot(0) != target.hunk_slot || !std::ranges::includes(target.available_hunks, hunks)) invalid();
        return;
    }
    const auto action = [&](std::size_t step) {
        const auto expected = target.actions[slot(step)];
        if (expected == UndoTarget::Action::Blocked) invalid();
        return expected;
    };
    for (std::size_t i = 0; i < completed.size(); ++i) {
        const bool removal = action(i) == UndoTarget::Action::Remove;
        if (completed[i].kind != UndoReceipt::Kind::Skipped &&
            removal != (completed[i].kind == UndoReceipt::Kind::Removed)) invalid();
    }
    if (!pending.empty() &&
        (action(completed.size()) == UndoTarget::Action::Remove) != (pending.kind == UndoIntent::Kind::Remove))
        invalid();
}

void UndoProgress::validate_next(const UndoProgress* prior) const {
    validate();
    if (!prior) {
        if (!completed.empty()) invalid();
        return;
    }
    // One new intent or its matching receipt, never a jump, rewind or change of operation.
    // 每次只能登记一项操作或对应的完成回执，不可跳步、回退或改变操作类型。
    if (prior->checkpoint != checkpoint || prior->total != total || prior->newer != newer ||
        prior->hunks != hunks || prior->hunk_checksum != hunk_checksum ||
        prior->slots.empty() != slots.empty() || prior->slots.size() > slots.size() ||
        !std::equal(prior->slots.begin(), prior->slots.end(), slots.begin())) invalid();
    if (prior->pending.empty()) {
        if (pending.empty() || completed != prior->completed) invalid();
    } else if (!pending.empty() || completed.size() != prior->completed.size() + 1 ||
               !std::equal(prior->completed.begin(), prior->completed.end(), completed.begin()) ||
               (completed.back().kind != UndoReceipt::Kind::Skipped &&
                (prior->pending.kind == UndoIntent::Kind::Remove) !=
                (completed.back().kind == UndoReceipt::Kind::Removed)))
        invalid();
}

} // namespace mint（命名空间结束）
