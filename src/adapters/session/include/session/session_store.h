#pragma once

#include "session_api/session_repository.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mint {

// Persistence is opt-in. An unnamed conversation requires no storage directory.
// 只有显式命名的会话才会持久化。匿名会话无需存储目录。
class SessionStore final : public SessionRepository {
public:
    SessionStore(const std::filesystem::path& workspace, std::string_view endpoint);
    std::string list() const;
    std::vector<std::string> recent(std::size_t limit = 100) const;
    std::vector<std::pair<std::string, std::string>> recent_entries(std::size_t limit = 100) const;
    ConversationState open(const std::string& name, bool allow_new = false) const override;
    // Offline inspection does not bind an endpoint or authorize mutation.
    // 离线查看不绑定端点，也不会授予修改权限。
    ConversationState inspect(const std::string& name) const;
    void check_current(const ConversationState& state) const override;
    void save(ConversationState& state, std::string name) const override;
    std::unique_ptr<TaskLease> acquire_task(const ConversationState& state) const override;
    void save_progress(ConversationState& state) const override;
    bool remove(const std::string& name) const override;
    std::unique_ptr<EditJournal> edit_journal(ConversationState& state) const override;
    InterruptedTurn load_interrupted(const ConversationState& state) const override;
    CheckpointArchive load_checkpoints(const ConversationState& state) const override;
    std::unique_ptr<CheckpointUpdate> checkpoint_update(ConversationState& state, std::string name) const override;

private:
    class Update;
    std::string workspace_;
    std::string endpoint_id_;
    std::filesystem::path directory(bool create) const;
    ConversationState lookup(const std::string& name, bool allow_new, bool check_endpoint) const;
    ConversationState load(const std::filesystem::path& file, bool check_endpoint) const;
};

} // namespace mint（命名空间结束）
