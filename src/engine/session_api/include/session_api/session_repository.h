#pragma once

#include "checkpoints/checkpoint_archive.h"
#include "core/session.h"
#include "core/text.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint {

// Each repository owns its immutable snapshot metadata. Hosts only inspect recovery capabilities.
// 每个存储实现拥有不可变的快照元数据，宿主只需查询恢复能力。
struct SessionMetadata {
    virtual ~SessionMetadata() = default;
    virtual bool has_checkpoints() const noexcept = 0;
    virtual bool has_interrupted_edits() const noexcept = 0;
};

// Hold ownership across inference, side effects and final publication, independently of the short index lock.
// 在推理、副作用和最终发布期间持续持有任务所有权，与短期索引锁相互独立。
struct TaskLease {
    virtual ~TaskLease() = default;
};

struct ConversationState {
    Session session;
    std::string name;
    std::uint64_t revision = 0;
    std::shared_ptr<const SessionMetadata> metadata{};
    std::optional<UndoProgress> undo{};
    std::string forked_from{};
    bool requires_resume = false;
    // Optional display label. Session identity and file names always use name.
    // 标题仅用于显示，会话标识和存储路径始终使用 name。
    std::string title{};

    static bool valid_title(std::string_view text) {
        return text.empty() || (text.size() <= 160 && text.find_first_not_of(' ') != text.npos &&
               text.find_first_of("\t\r\n") == text.npos && is_text(text) && !unsafe_display(text));
    }

    bool has_checkpoints() const noexcept { return metadata && metadata->has_checkpoints(); }
    bool has_interrupted_edits() const noexcept { return metadata && metadata->has_interrupted_edits(); }
};

// Acquire after approval. The revision stays locked across file recovery and publication.
// 审批后才获取锁，在恢复文件和发布新存档期间保持会话版本锁定。
class CheckpointUpdate {
public:
    virtual ~CheckpointUpdate() = default;
    virtual void record(const UndoProgress&) {
        throw std::runtime_error("Undo progress storage is unavailable.");
    }
    // Only a prepared operation that never reached publication may abandon its intent.
    // 只有已准备但未发布的操作可以撤回意图记录。
    virtual bool abandon_intent() { return false; }
    virtual void publish(const CheckpointArchive& archive) = 0;
};

// Recheck the revision before publication. If a visible revision cannot be synced, require resume.
// 发布前复查版本。如果已可见的版本无法同步，必须重新加载会话。
class SessionRepository {
public:
    virtual ~SessionRepository() = default;
    virtual ConversationState open(const std::string& name, bool allow_new = false) const = 0;
    virtual void check_current(const ConversationState& state) const = 0;
    virtual void save(ConversationState& state, std::string name) const = 0;
    virtual std::unique_ptr<TaskLease> acquire_task(const ConversationState&) const {
        throw std::runtime_error("Durable task locking is unavailable.");
    }
    // Publish a durable task while preserving the current edit journal and archive.
    // 发布持久任务进度，同时保留当前编辑日志和检查点存档。
    virtual void save_progress(ConversationState&) const {
        throw std::runtime_error("Durable task storage is unavailable.");
    }
    virtual bool remove(const std::string&) const {
        throw std::runtime_error("Session deletion is unavailable.");
    }
    virtual std::unique_ptr<EditJournal> edit_journal(ConversationState&) const { return {}; }
    virtual InterruptedTurn load_interrupted(const ConversationState&) const {
        throw std::runtime_error("Turn journal is unavailable.");
    }
    virtual CheckpointArchive load_checkpoints(const ConversationState&) const {
        throw std::runtime_error("Checkpoint storage is unavailable.");
    }
    virtual std::unique_ptr<CheckpointUpdate> checkpoint_update(ConversationState&, std::string) const {
        throw std::runtime_error("Checkpoint storage is unavailable.");
    }
};

} // namespace mint（命名空间结束）
