#include "turn_journal.h"
#include "checkpoint_codec.h"
#include "session_file.h"

#include <random>
#include <stdexcept>
#include <utility>

namespace mint::turn_journal {
namespace fs = std::filesystem;

bool valid_id(std::string_view id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
}

std::string generation() {
    std::random_device random;
    std::string id;
    for (int i = 0; i < 4; ++i) {
        const auto word = random();
        for (unsigned bit = 0; bit < 32; bit += 4) id += "0123456789abcdef"[(word >> bit) & 15];
    }
    return id;
}

namespace {

fs::path entry(fs::path session, const std::string& id) {
    if (!valid_id(id)) throw std::runtime_error("Invalid recovery entry.");
    return session.replace_extension(id + ".edit");
}

std::string binding(const std::string& scope, const std::string& id) {
    return scope + '\0' + id;
}

void remove_entry(const fs::path& session, const std::string& scope, const std::string& id) noexcept {
    if (id.empty()) return;
    try {
        const auto file = entry(session, id);
        const auto bytes = session_file::read(file, checkpoint_codec::max_edit_size);
        checkpoint_codec::checked_edit_payload(bytes, binding(scope, id));
        std::error_code ignored;
        if (fs::is_regular_file(fs::symlink_status(file, ignored))) fs::remove(file, ignored);
    } catch (...) {
        // Never remove an entry that can no longer be attributed to this write.
        // 无法确认归属的记录一律保留。
    }
}

fs::path writer_lock(const fs::path& session) {
    auto leaf = session.filename();
    return leaf.replace_extension("writer");
}

class Journal final : public EditJournal {
public:
    Journal(fs::path session, std::string scope, Publish publish)
        : session_(std::move(session)), scope_(std::move(scope)), publish_(std::move(publish)) {}

    bool requires_resume() const noexcept override { return uncertain_; }

    void command_approved(std::size_t commands) override {
        require_current();
        if (commands > CheckpointArchive::max_commands || commands <= index_.commands)
            throw std::invalid_argument("Invalid shell approval count in edit journal.");
        // Persist approvals after the last edit too. Shell-only turns have no recovery record.
        // 最后一次文件编辑之后的命令审批也需持久化。纯命令轮次不创建恢复记录。
        if (index_.empty()) {
            index_.commands = commands;
            return;
        }
        auto next = index_;
        next.commands = commands;
        publish_index(std::move(next));
    }

    void prepare(const ArchivedEdit& edit, std::size_t slot, std::size_t commands) override {
        require_current();
        if (commands > CheckpointArchive::max_commands || commands < index_.commands)
            throw std::invalid_argument("Invalid shell approval count in edit journal.");
        if (!index_.pending.empty() || slot > index_.applied.size() || slot >= CheckpointArchive::max_files)
            throw std::logic_error("Invalid recovery slot.");
        // Only the named session is busy between tool calls. Other chats can continue saving.
        // 工具调用之间只锁定当前命名会话，其他对话仍可正常保存。
        if (!lock_) lock_ = std::make_unique<session_file::Lock>(session_.parent_path(), writer_lock(session_));
        auto next = index_;
        next.pending = generation();
        next.commands = commands;
        const auto bytes = checkpoint_codec::encode_edit(edit, binding(scope_, next.pending));
        session_file::replace(entry(session_, next.pending), bytes, true);
        try {
            publish_index(next);
        } catch (const session_file::PublishedError&) {
            throw;
        } catch (...) {
            remove_entry(session_, scope_, next.pending);
            throw;
        }
        slot_ = slot;
    }

    void applied(std::string version) override {
        require_current();
        if (index_.pending.empty() || version.empty() || version.size() > CheckpointArchive::max_version)
            throw std::logic_error("Missing recovery receipt.");
        auto next = index_;
        std::string superseded;
        if (slot_ == next.applied.size()) next.applied.emplace_back();
        else superseded = next.applied[slot_].id;
        next.applied[slot_] = {std::exchange(next.pending, {}), std::move(version)};
        publish_index(std::move(next));
        remove_entry(session_, scope_, superseded);
    }

private:
    void require_current() const {
        if (uncertain_) throw std::runtime_error("Resume the session before editing.");
    }
    void publish_index(JournalIndex next) {
        try {
            publish_(next);
        } catch (const session_file::PublishedError&) {
            index_ = std::move(next);
            uncertain_ = true;
            throw;
        }
        index_ = std::move(next);
    }

    bool uncertain_ = false;
    fs::path session_;
    std::string scope_;
    Publish publish_;
    std::unique_ptr<session_file::Lock> lock_;
    JournalIndex index_;
    std::size_t slot_ = 0;
};

} // namespace（匿名命名空间）

std::unique_ptr<EditJournal> create(fs::path session, std::string scope, Publish publish) {
    return std::make_unique<Journal>(std::move(session), std::move(scope), std::move(publish));
}

InterruptedTurn read(const fs::path& session, const std::string& scope, const JournalIndex& index) {
    const session_file::Lock idle(session.parent_path(), writer_lock(session));
    const auto load = [&](const std::string& id) {
        const auto bytes = session_file::read(entry(session, id), checkpoint_codec::max_edit_size);
        return checkpoint_codec::decode_edit(bytes, binding(scope, id));
    };
    InterruptedTurn turn;
    turn.commands = index.commands;
    std::size_t remaining = CheckpointArchive::max_bytes;
    for (const auto& item : index.applied) {
        auto edit = load(item.id);
        const auto bytes = edit.before.size() + edit.after.size();
        if (bytes > remaining) throw std::runtime_error("Recovery data exceeds checkpoint capacity.");
        remaining -= bytes;
        edit.version = item.version;
        turn.applied.push_back(std::move(edit));
    }
    if (!index.pending.empty()) turn.pending = load(index.pending);
    return turn;
}

void discard(const fs::path& session, const std::string& scope, const JournalIndex& index) noexcept {
    for (const auto& file : index.applied) remove_entry(session, scope, file.id);
    remove_entry(session, scope, index.pending);
}

} // namespace mint::turn_journal（命名空间结束）
