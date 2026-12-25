#pragma once

#include "core/message.h"
#include "core/plan.h"
#include "core/summary.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace mint {

std::size_t storage_archive_count(std::span<const Message> history);

// Recovery uses stable worker IDs. Private drafts are never reconstructed from a report.
// 恢复使用稳定的子代理编号，绝不根据报告重建私有草稿。
struct WorkerProgress {
    std::string id;
    std::string task;
    std::string status = "pending";
    std::string report;
    std::vector<std::string> depends_on;
    std::size_t attempts = 0;
    std::size_t requests = 0;
    std::size_t calls = 0;
    // A missing key denotes a legacy snapshot with unknown worker identity.
    // 缺少配置标识表示旧快照未记录子代理身份。
    std::string agent{};
    std::optional<std::uint64_t> profile_key{0};
    bool operator==(const WorkerProgress&) const = default;
};

bool valid_worker_progress(const std::vector<WorkerProgress>& workers) noexcept;

// A continuation carries intent and observed progress, never provider replay or executable arguments.
// 续跑仅保留原始意图和已观察到的进度，不保存服务端回放或可执行参数。
struct PausedTask {
    static constexpr std::size_t max_question = 8192;
    static constexpr std::size_t max_actions = 256;
    static constexpr std::size_t max_workers = 8;
    std::string question;
    TaskPlan plan;
    std::vector<std::uint64_t> actions;
    std::size_t succeeded = 0;
    std::size_t failed = 0;
    bool plan_only = false;
    std::optional<std::uint64_t> verification{};
    std::optional<std::uint64_t> proposal{};
    bool durable = false;
    std::vector<WorkerProgress> workers{};
};

class Session {
public:
    // Storage safety ceiling, independent of the model's token-based compression policy.
    // 存储保护上限，与按模型 token 占用触发的压缩策略相互独立。
    static constexpr std::size_t max_exchanges = 4096;
    static constexpr std::size_t max_traces_per_exchange = 16;
    static constexpr std::size_t max_trace_summary_bytes = 160;
    const std::vector<Message>& history() const { return history_; }
    std::uint64_t proposal_key(std::size_t exchange) const;
    // Links are optional. Never infer ownership from the order of chat and file snapshots.
    // 关联为可选数据，不能根据对话与文件快照的顺序推断归属。
    std::size_t checkpoint(std::size_t exchange) const { return checkpoint_ids_.at(exchange); }
    void link_checkpoint(std::size_t id);
    std::span<const ToolTrace> tool_traces(std::size_t exchange) const;
    struct PlanRevision {
        std::size_t exchange;
        TaskPlan value;
    };
    static constexpr std::size_t max_plan_revisions = 32;
    const TaskPlan& plan() const;
    std::span<const PlanRevision> plans() const { return plans_; }
    void set_plan(TaskPlan plan);
    void clear_plans() { plans_.clear(); }
    bool awaiting_approval() const { return awaiting_approval_; }
    void await_approval(bool pending) { awaiting_approval_ = pending; }
    const std::optional<PausedTask>& paused() const { return paused_; }
    void pause(PausedTask task) { paused_ = std::move(task); }
    void discard_pause() { paused_.reset(); }
    const ConversationSummary& summary() const { return summary_; }
    void set_summary(ConversationSummary summary) { summary_ = std::move(summary); }
    void clear() { *this = {}; }
    void remember(std::string question, std::string answer, std::vector<ToolTrace> traces = {});
    std::size_t rewind(std::size_t exchanges = 1);
    void archive(std::size_t exchanges);

private:
    std::vector<Message> history_;
    std::vector<std::size_t> checkpoint_ids_;
    std::vector<std::vector<ToolTrace>> tool_traces_;
    std::vector<PlanRevision> plans_;
    ConversationSummary summary_;
    bool awaiting_approval_ = false;
    std::optional<PausedTask> paused_;
};

} // namespace mint（命名空间结束）
