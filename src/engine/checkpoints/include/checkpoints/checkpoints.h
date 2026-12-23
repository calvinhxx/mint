#pragma once

#include "checkpoints/checkpoint_archive.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace mint {

using RecordUndo = std::function<void(const UndoProgress&)>;

struct UndoOptions {
    std::vector<std::string> paths{};
    bool skip_conflicts = false;
    // An engaged selection targets one existing file. An empty list selects every remaining hunk.
    // 启用按块撤销时只处理一个已有文件。空列表选中所有剩余变更块。
    std::optional<std::vector<std::size_t>> hunks{};
};

// Hosts drive one turn at a time. File bodies stay separate from the model's conversation.
// 宿主逐轮驱动，文件内容与模型对话分开存放。
class Checkpoints {
public:
    virtual ~Checkpoints() = default;
    virtual void begin_turn(EditJournal* journal = nullptr) = 0;
    virtual std::string finish_turn() = 0;
    virtual std::size_t completed_checkpoint() const noexcept { return 0; }
    virtual void clear() = 0;
    virtual CheckpointArchive archive() const = 0;
    virtual void restore(CheckpointArchive archive) = 0;
    virtual CheckpointArchive recover(CheckpointArchive previous, InterruptedTurn turn) const = 0;
    virtual CheckpointArchive recover_undo(CheckpointArchive archive, const UndoProgress& progress) const = 0;
    virtual bool dirty() const = 0;
    virtual bool empty() const = 0;
    virtual void saved() = 0;
    virtual std::string list() const = 0;
    virtual std::string diff(std::size_t id = 0, const std::vector<std::string>& paths = {}) const = 0;
    virtual std::string undo(std::size_t id, const std::function<bool(std::string_view)>& approve,
                             const std::function<bool()>& cancelled = {}, const RecordUndo& record = {},
                             const UndoOptions& options = {}) = 0;
};

} // namespace mint（命名空间结束）
