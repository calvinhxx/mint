#pragma once

#include "agent/agent.h"
#include "checkpoints/checkpoints.h"
#include "inference/model_router.h"
#include "runtime/event_bus.h"
#include "runtime/result.h"
#include "session_api/session_repository.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace mint {

// One active conversation per runtime. Callbacks are synchronous and scoped to ask().
// Inspect state on the owning thread. Overlapping mutations are rejected.
// 每个运行时管理一个活动会话。回调同步执行且仅在本次 ask() 内有效。
// 请在所属线程读取状态。运行时拒绝重叠的修改操作。
class AgentRuntime {
public:
    AgentRuntime(ToolRegistry tools, ModelRouter models, AgentConfig config = {},
                 std::unique_ptr<SessionRepository> storage = {}, AgentBackends backends = {},
                 std::optional<std::uint64_t> run_limit_nano_usd = {},
                 std::shared_ptr<Checkpoints> checkpoints = {});
    ~AgentRuntime();
    AgentRuntime(const AgentRuntime&) = delete;
    AgentRuntime& operator=(const AgentRuntime&) = delete;
    AgentRuntime(AgentRuntime&&) = delete;
    AgentRuntime& operator=(AgentRuntime&&) = delete;

    // Drain the subscription before destroying state borrowed by a callback on another thread.
    // 若回调从其他线程借用对象，销毁该对象前应等待退订完成。
    [[nodiscard]] EventBus::Subscription subscribe(EventBus::Listener listener);
    TurnResult ask(std::string question, const TurnOptions& options = {}, const AgentEvents& events = {});
    // Replace models between turns without moving the conversation to another endpoint.
    // 仅在轮次之间更换模型，不将当前对话迁移到其他端点。
    void replace_models(ModelRouter models);
    // Start a fresh chat with a separately scoped repository.
    // 新建空白对话并绑定独立作用域的存储库。
    void start_provider_chat(ModelRouter models, std::unique_ptr<SessionRepository> storage);
    // Switch endpoints while carrying in-memory chat history, summary, and plan into an anonymous session.
    // 切换端点并将内存中的对话历史、摘要和计划保留至新的匿名会话。
    void switch_provider_preserving_chat(ModelRouter models, std::unique_ptr<SessionRepository> storage);
    bool open(const std::string& name, bool allow_new = false, RecoveredUndo* undo = nullptr);
    void save(std::string name);
    void fork_session(std::string name, std::size_t rewind_count = 0);
    void archive_through(std::size_t exchanges);
    void set_session_title(std::string title);
    bool remove_session(const std::string& name);
    const Checkpoints* checkpoints() const { return checkpoints_.get(); }
    std::string undo(std::size_t id, const std::function<bool(std::string_view)>& approve,
                     const std::function<bool()>& cancelled = {}, const UndoOptions& options = {});
    void clear();
    std::size_t rewind(std::size_t exchanges = 1);
    bool clear_plan();
    void dismiss_proposal();
    void discard_paused_task();
    bool clear_summary();
    CompactionPreview preview_compaction(bool semantic = false) const;
    CompactionResult compact_now(bool semantic = false, const std::function<bool()>& cancelled = {});
    std::vector<CoordinatedTask> active_tasks() const;
    bool cancel_task(std::size_t id);

    const ConversationState& state() const { return state_; }
    const std::optional<TurnUsage>& last_usage() const { return last_usage_; }
    const RunUsage& run_usage() const { return run_usage_; }
    const ModelRouter& models() const { return models_; }
    std::size_t max_steps() const { return agent_.config().max_steps; }
    bool worker_edits() const { return bool(agent_.config().worker_edits); }

private:
    class Monitor;
    void change_provider(ModelRouter models, std::unique_ptr<SessionRepository> storage, bool keep_chat);
    bool has_unsaved_conversation() const;
    const SessionRepository& repository() const;
    void persist(std::string name);
    void detach();
    void reset_conversation(ConversationState next);
    void commit_session_change(ConversationState next);
    void finish_turn(TurnResult& result, const TurnOptions& options, bool checkpoint_started);
    void compact_after_turn(const TurnOptions& options);

    std::atomic_flag busy_{};
    mutable std::mutex board_mutex_;
    std::shared_ptr<TaskBoard> task_board_;
    ModelRouter models_;
    std::unique_ptr<Monitor> monitor_;
    Agent agent_;
    std::unique_ptr<SessionRepository> storage_;
    std::shared_ptr<Checkpoints> checkpoints_;
    ConversationState state_;
    std::optional<TurnUsage> last_usage_;
    RunUsage run_usage_;
};

} // namespace mint（命名空间结束）
