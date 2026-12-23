#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct ArchivedEdit {
    std::string path;
    bool created = false;
    std::string before;
    std::string after;
    std::string version;
    // The previous group for this path ended at our exact starting version.
    // 此路径上一组变更的最终版本与本次起始版本完全相同。
    bool linked = false;
    std::vector<std::size_t> undone{};
    // Preserve the exact splitter used for the original hunk IDs, including interrupted undo.
    // 保留原始变更块编号使用的分块方式，包含撤销中断时的记录。
    bool extended_hunks = false;
    bool matches_expected(std::string_view bytes) const;
    std::vector<std::size_t> remaining_hunks() const;
};

struct ArchivedCheckpoint {
    std::size_t id = 0;
    std::size_t commands = 0;
    std::vector<ArchivedEdit> files;
};

// Cache only the allowed operations while the session revision is locked.
// 锁定会话版本期间，只缓存各文件允许执行的操作。
struct UndoTarget {
    enum class Action { Blocked, Remove, Restore };
    std::size_t checkpoint = 0;
    std::size_t newer = 0;
    std::vector<Action> actions;
    std::vector<std::size_t> available_hunks{};
    std::size_t hunk_slot = 0;
};

struct UndoIntent {
    enum class Kind { None, Remove, Restore, PatchHunks };
    Kind kind = Kind::None;
    std::string token{};
    bool empty() const noexcept { return kind == Kind::None; }
    static UndoIntent parse(std::string_view wire);
    std::string format() const;
    bool operator==(const UndoIntent&) const = default;
};

struct UndoReceipt {
    enum class Kind { Removed, Restored, PatchedHunks, Skipped, Unverified };
    Kind kind = Kind::Unverified;
    std::string version{};
    static UndoReceipt parse(std::string_view wire);
    std::string format() const;
    bool operator==(const UndoReceipt&) const = default;
};

// Receipts correspond to the immutable checkpoint's files in reverse order.
// 回执按不可变检查点中的文件逆序排列。
struct UndoProgress {
    static constexpr std::string_view restore = "restore:";
    static constexpr std::string_view restored = "restored:";
    static constexpr std::string_view patch = "hunks:";
    static constexpr std::string_view patched = "hunks-done:";
    std::size_t checkpoint = 0;
    std::size_t total = 0;
    std::vector<UndoReceipt> completed{};
    UndoIntent pending{};
    // Selective operations record original file indices. An empty list denotes a full reverse-order undo.
    // 选择性撤销记录原始文件下标。空列表表示整组逆序撤销。
    std::vector<std::size_t> slots{};
    // Count later groups in the immutable generation. Legacy records always target the newest one.
    // 记录不可变存档中较新检查点的数量。旧版记录只对应最新检查点。
    std::size_t newer = 0;
    std::vector<std::size_t> hunks{};
    std::uint64_t hunk_checksum = 0;
    std::size_t slot(std::size_t step) const;
    void validate() const;
    void validate_against(const UndoTarget& target) const;
    void validate_next(const UndoProgress* prior) const;
    bool operator==(const UndoProgress&) const = default;
};

// A turn in progress retains one net edit per path and at most one prepared publication.
// 正在执行的轮次为每个路径保留一份净变更，另有至多一份准备发布的写入。
struct InterruptedTurn {
    std::vector<ArchivedEdit> applied;
    ArchivedEdit pending{};
    std::size_t commands = 0;
    void validate() const;
};

class EditJournal {
public:
    virtual ~EditJournal() = default;
    // A visible but unsynced revision must be reconciled before another command or edit.
    // 已发布但未同步的版本必须先重新加载，才能继续执行命令或编辑。
    virtual bool requires_resume() const noexcept { return false; }
    virtual void command_approved(std::size_t) {}
    virtual void prepare(const ArchivedEdit& edit, std::size_t slot, std::size_t commands) = 0;
    virtual void applied(std::string version) = 0;
};

struct RecoveredUndo {
    std::size_t checkpoint = 0;
    std::size_t total = 0;
    std::size_t remaining = 0;
    bool selective = false;
    std::size_t hunks = 0;
    bool hunks_applied = false;
};

struct CheckpointArchive {
    static constexpr std::size_t max_path = 1024;
    static constexpr std::size_t max_version = 512;
    static constexpr std::size_t max_file = 4 * 1024 * 1024;
    static constexpr std::size_t max_commands = 256;
    static constexpr std::size_t max_turns = 12;
    static constexpr std::size_t max_hunks = 256;
    static constexpr std::size_t max_files = 32;
    static constexpr std::size_t max_bytes = 32 * 1024 * 1024;
    std::size_t next_id = 1;
    std::vector<ArchivedCheckpoint> turns;
    std::size_t validate() const;
    RecoveredUndo recovered_undo(const UndoProgress& progress) const;
    UndoTarget undo_target(std::size_t newer, std::size_t hunk_slot = max_files) const;
    static bool paths_overlap(std::string_view left, std::string_view right);
    static bool valid_path(std::string_view path);
    static void validate_edit(const ArchivedEdit& edit, bool allow_reverted = false);
};

} // namespace mint（命名空间结束）
