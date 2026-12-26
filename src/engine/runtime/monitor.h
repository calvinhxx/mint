#pragma once

#include "runtime/agent_runtime.h"

#include <array>
#include <map>
#include <vector>

namespace mint {

// Only the runtime can publish events on its bus. The monitor holds no per-call callbacks.
// 只有运行时可以向自己的总线发布事件。监视器不保存单轮回调。
class AgentRuntime::Monitor {
public:
    explicit Monitor(ModelRouter& models) : models_(models) {}
    EventBus bus;
    ExternalUsage external;
    std::size_t steps_used = 0;

    void begin(TurnStarted limits, std::optional<std::uint64_t> run_balance);
    AgentEvents observe(const AgentEvents& callbacks, const Agent& agent, const TurnOptions& options,
                        const TaskBoard* board);
    ModelReply operator()(const Turn& turn);
    void flush_workers(const TurnOptions& options);
    void retry(InferenceRetry event, std::size_t child, bool buffered, const TurnOptions& options);
    void summary_finished(SemanticSummaryFinished event) { emit(event); }
    std::size_t finish(TurnStatus status, const BudgetSnapshot& budget);

private:
    using Clock = std::chrono::steady_clock;
    void emit(EventData data, std::size_t child = 0, bool buffered = false);
    void publish(RuntimeEvent& event);
    void notify_retry(InferenceRetry event, std::size_t child, bool buffered, const TurnOptions& options);
    void update_budget(const BudgetSnapshot& budget);

    ModelRouter& models_;
    Clock::time_point start_;
    std::uint64_t turn_id_ = 0;
    std::size_t sequence_ = 0;
    std::size_t errors_ = 0;
    std::size_t started_ = 0;
    std::size_t finished_ = 0;
    BudgetSnapshot budget_;
    std::optional<std::uint64_t> run_balance_;
    std::vector<std::string> tool_names_;
    std::map<std::string, ToolAccess> tool_access_;
    std::array<std::vector<RuntimeEvent>, AgentConfig::subagent_limit> workers_;
};

} // namespace mint（命名空间结束）
