#pragma once

#include "agent/agent.h"
#include "inference/budget.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

namespace mint {

enum class TurnStatus { Completed, Cancelled, Failed, SaveFailed };
enum class ExecutionStatus { Succeeded, Failed, Cancelled };

struct TurnStarted {
    std::size_t max_steps;
    std::size_t max_calls;
};

struct InferenceStarted {
    std::size_t step;
    bool answer_only;
};

struct InferenceFinished {
    std::size_t step;
    ExecutionStatus status;
    std::size_t tool_calls;
    std::chrono::microseconds duration{};
};

struct ParallelReadsStarted {
    std::size_t step;
    std::size_t workers;
};

// Match tool events by a local index. Never expose provider IDs, arguments or results.
// 使用本地序号匹配工具事件，不暴露服务端标识、参数或返回内容。
struct ToolStarted {
    std::size_t step;
    std::size_t index;
    std::string name;
    ToolAccess access = ToolAccess::ReadOnly;
};

struct ToolFinished {
    std::size_t step;
    std::size_t index;
    ExecutionStatus status;
    bool reused;
    std::optional<std::chrono::microseconds> duration{};
};

struct PlanUpdated {
    std::size_t steps;
    std::size_t completed;
    std::size_t blocked;
    std::size_t active_step;
};

struct ParallelSubagentsStarted { std::size_t workers = 2; };
struct SubagentStarted {
    bool external = false;
};

struct SubagentFinished {
    std::size_t requests;
    std::size_t calls;
    bool external = false;
};

struct BudgetUpdated {
    BudgetSnapshot budget;
};

// This charge is included in the next cumulative budget event. No summary content leaves the runtime.
// 下次累计预算事件包含这笔费用，事件不携带摘要正文。
struct SemanticSummaryFinished {
    ExecutionStatus status;
    BudgetSnapshot usage;
    std::chrono::microseconds duration{};
};

// Only accepted external reports contribute counts. Their costs are outside Mint's API ledger.
// 只合计已接收的外部报告。外部费用不计入 Mint 的 API 账本。
struct ExternalUsage {
    std::size_t scheduled = 0;
    std::size_t completed = 0;
    std::size_t requests = 0;
    std::size_t calls = 0;

    bool operator==(const ExternalUsage&) const = default;
};

struct TurnFinished {
    TurnStatus status;
    BudgetSnapshot budget;
    ExternalUsage external{};
};

using EventData = std::variant<TurnStarted, InferenceStarted, InferenceFinished, ParallelReadsStarted,
                               ToolStarted, ToolFinished, PlanUpdated, ParallelSubagentsStarted,
                               SubagentStarted, SubagentFinished, BudgetUpdated, TurnFinished, SemanticSummaryFinished,
                               InferenceRetry>;

// Sequence numbers describe delivery order within a turn. Agent 0 is the parent.
// 序号表示本轮的事件投递顺序。代理编号 0 表示主代理。
struct RuntimeEvent {
    std::uint64_t turn_id = 0;
    std::size_t sequence = 0;
    std::size_t subagent_id = 0;
    EventData data{};
    // Capture the offset at the source. Parallel workers can publish later and out of time order.
    // 在事件发生时记录时间偏移。并发工作线程的事件可能延后且未按时间顺序投递。
    std::chrono::microseconds elapsed{};
};

} // namespace mint（命名空间结束）
