#pragma once

#include "runtime/result.h"
#include "session_api/session_repository.h"

namespace mint {

// The parent owns one recovery record throughout a turn. Workers never access the repository.
// 整轮任务由主线程持有一份恢复记录，子任务不直接访问存储库。
class TaskRecovery {
public:
    TaskRecovery(ConversationState& state, SessionRepository* storage, TurnResult& result)
        : state_(state), storage_(storage), result_(result) {}
    void begin(const std::string& question, const AgentConfig& config, TurnOptions& options);
    void observe(AgentEvents& observed, const AgentEvents& host);
    void finish(TaskMode mode, bool interrupted);

private:
    void checkpoint();

    ConversationState& state_;
    SessionRepository* storage_;
    TurnResult& result_;
    std::unique_ptr<TaskLease> lease_;
    PausedTask progress_;
    bool worked_ = false;
    bool saved_ = false;
    bool counts_changed_ = false;
};

} // namespace mint（命名空间结束）
