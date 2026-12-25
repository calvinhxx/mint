#pragma once

#include "checkpoints/checkpoints.h"
#include "edit_file.h"
#include "workspace/edit.h"
#include "workspace/worker_batch.h"

#include <deque>
#include <stdexcept>
#include <vector>

namespace mint {

class EditHistory final : public Checkpoints {
public:
    using RestoreCallback = std::function<void(const std::filesystem::path&)>;
    explicit EditHistory(const std::filesystem::path& root, RestoreCallback on_restore = {})
        : root_(root), on_restore_(std::move(on_restore)) {}
    void begin_turn(EditJournal* journal = nullptr) override;
    std::string finish_turn() override;
    std::size_t completed_checkpoint() const noexcept override { return completed_id_; }
    void clear() override;
    CheckpointArchive archive() const override;
    void restore(CheckpointArchive archive) override;
    CheckpointArchive recover(CheckpointArchive previous, InterruptedTurn turn) const override;
    CheckpointArchive recover_undo(CheckpointArchive archive, const UndoProgress& progress) const override;
    bool dirty() const override { return dirty_; }
    bool empty() const override { return history_.empty(); }
    void saved() override { dirty_ = false; }
    std::string list() const override;
    std::string diff(std::size_t id, const std::vector<std::string>& paths) const override;
    std::string undo(std::size_t id, const std::function<bool(std::string_view)>& approve,
                     const std::function<bool()>& cancelled, const RecordUndo& record,
                     const UndoOptions& options) override;
    void approve_command(const std::function<void()>& confirm);
    void check_new_edit(const std::filesystem::path& path, std::size_t size) const;
    bool commit(const std::filesystem::path& path, bool create, edit_file::Snapshot before,
                std::string after, const std::function<void()>& confirm, const std::function<bool()>& cancelled);
    void publish_workers(const std::vector<WorkerFile>& files, const ApproveEdit& approve,
                         const std::function<void()>& verify, const std::function<bool()>& cancelled);

private:
    // Approval and cancellation callbacks must not replace the checkpoint being reviewed.
    // 审批与取消回调不能替换正在审核的检查点。
    class Operation {
    public:
        explicit Operation(bool& busy) : busy_(busy) {
            if (busy_) throw std::logic_error("Checkpoint operation already in progress.");
            busy_ = true;
        }
        ~Operation() { busy_ = false; }
        Operation(const Operation&) = delete;
        Operation& operator=(const Operation&) = delete;
    private:
        bool& busy_;
    };

    struct Change {
        std::filesystem::path path;
        bool created;
        std::string before;
        edit_file::Snapshot after;
        std::size_t previous = 0;
        std::string stored_version{};
        std::vector<std::size_t> undone{};
        bool extended_hunks = true;
        std::string label() const;
        edit_file::Snapshot expected() const;
        bool matches(const edit_file::Snapshot& snapshot) const;
    };
    struct Checkpoint {
        std::size_t id = 0;
        std::vector<Change> files;
        std::size_t commands = 0;
        std::size_t bytes() const;
        std::string title() const;
        std::vector<std::size_t> select(const std::vector<std::string>& paths) const;
    };
    void check_edit(const std::filesystem::path& path, const edit_file::Snapshot& before, std::size_t size) const;
    bool publish(const std::filesystem::path& path, bool create, edit_file::Snapshot before,
                 std::string after, const std::function<bool()>& cancelled);
    std::string undo_hunks(Checkpoint& turn, std::size_t slot, const UndoOptions& options,
                           const std::function<bool(std::string_view)>& approve,
                           const std::function<bool()>& cancelled, const RecordUndo& record);
    void rebind(const Change& change, std::shared_ptr<const edit_file::Identity> restored);
    std::size_t trim();
    std::size_t newer_checkpoint(std::size_t id, const Change& change) const;
    bool current(const Change& change) const;
    std::filesystem::path root_;
    RestoreCallback on_restore_;
    std::deque<Checkpoint> history_;
    std::size_t completed_id_ = 0;
    std::size_t next_id_ = 1;
    bool active_ = false;
    bool busy_ = false;
    bool verifying_ = false;
    bool approving_ = false;
    bool rolled_back_ = false;
    bool dirty_ = false;
    EditJournal* journal_ = nullptr;
    bool incomplete_ = false;
};

} // namespace mint（命名空间结束）
