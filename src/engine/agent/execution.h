#pragma once

#include "agent/agent.h"
#include "progress.h"
#include "project_context.h"

#include <set>

namespace mint {

inline constexpr auto plan_tool = "update_plan";
inline constexpr auto skill_tool = "load_skill";
inline constexpr auto ask_user_tool = "ask_user";

// Build the delegate_task spec, adding the optional agent field only when profiles exist.
// 构建 delegate_task 工具规格，仅在配置了自定义代理时附带可选 agent 参数。
const ToolSpec& delegation_tool_spec(bool durable, bool editing, bool with_profiles);
bool invalidate_worker_reports(std::vector<WorkerProgress>& workers,
                               const std::vector<AgentProfile>& profiles, bool editing);

// All callbacks, tool caches and plan bookkeeping belong to a single question.
// 回调、工具缓存和计划状态均限定在单次提问中。
struct Agent::Execution {
    const Agent& agent;
    const AgentConfig& config;
    Session& session;
    const TurnOptions& options;
    const AgentEvents& events;
    Counts& counts;
    const std::size_t child_id;
    const bool parallel;
    const std::size_t group_start;
    const std::size_t group_size;
    const std::size_t slot;
    const bool plan_only;
    const bool verify_answer;
    const bool batch_reads;
    const std::optional<ToolRegistry> research;
    const ToolRegistry& available;

    ToolRegistry::TurnCache cache;
    // Publishing progress replaces the pause record. Own the previous action keys for the whole turn.
    // 发布进度会替换暂停记录，整轮期间独立持有上一轮的操作标识。
    std::vector<std::uint64_t> prior_actions;
    ProgressGuard progress;
    TaskPlan plan;
    bool tracking = false;
    std::size_t output_repairs = 0;
    std::size_t stop_hook_repairs = 0;
    std::string guidance;
    std::set<std::string> failed_steps;
    // Completion requests for private drafts belong to this turn and never survive a restart.
    // 私有草稿的完成请求仅在当前轮次有效，重启后不会沿用。
    std::set<std::string> awaiting_merge;
    ToolRegistry local;
    std::set<std::string> call_ids;
    std::set<std::string> loaded_skills;
    std::size_t questions_asked = 0;
    std::vector<ToolTrace> traces;
    std::vector<WorkerProgress> workers;

    Execution(const Agent& owner, Session& chat, const TurnOptions& opts, const AgentEvents& observers,
              Counts& usage, std::size_t child, bool paired,
              std::size_t group_start = 0, std::size_t group_size = 1, std::size_t slot = 0);
    Execution(const Execution&) = delete;
    Execution& operator=(const Execution&) = delete;

    Turn build_turn(const std::string& question);
    std::string take_guidance();
    void read_inputs(Turn& turn);
    void dispatch(Turn& turn, ProjectContext& project, ModelReply reply);
    void record(const ToolCall& call, const ToolResult& result);
    void publish_workers(const Turn& turn);
    bool accept(Turn& turn, ModelReply& reply, std::string& question);
    std::string execute(std::string question);
};

} // namespace mint（命名空间结束）
