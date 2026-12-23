#pragma once

#include "agent/agent.h"
#include "progress.h"
#include "project_context.h"

#include <set>

namespace mint {

inline constexpr auto plan_tool = "update_plan";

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
    ProgressGuard progress;
    TaskPlan plan;
    bool tracking = false;
    std::size_t output_repairs = 0;
    std::string guidance;
    std::set<std::string> failed_steps;
    ToolRegistry local;
    std::set<std::string> call_ids;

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
    bool accept(Turn& turn, ModelReply& reply, std::string& question);
    std::string execute(std::string question);
};

} // namespace mint（命名空间结束）
