#pragma once

#include "inference/usage.h"
#include "runtime/event.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mint {

// Native provider totals for this runtime. Only finished turns are included, regardless of status.
// 当前运行时的原生服务累计用量，包含所有已结束的轮次，无论其状态如何。
struct RunUsage {
    BudgetSnapshot budget{};
    std::optional<std::uint64_t> limit_nano_usd{};
    BudgetSnapshot summaries{};

    std::optional<std::uint64_t> remaining_nano_usd() const noexcept {
        if (!limit_nano_usd) return std::nullopt;
        return budget.nano_usd < *limit_nano_usd ? *limit_nano_usd - budget.nano_usd : 0;
    }
};

// Only worker metadata crosses the public result boundary.
// 公开结果中只包含子任务元数据。
struct WorkerStatus {
    std::string id;
    std::string status;
    std::vector<std::string> depends_on;
    std::size_t attempts, requests, calls;
    explicit WorkerStatus(const WorkerProgress& worker)
        : id(worker.id), status(worker.status), depends_on(worker.depends_on),
          attempts(worker.attempts), requests(worker.requests), calls(worker.calls) {}
};

struct WorkerMerge {
    std::size_t files = 0;
    bool accepted = false;
    bool verified = false;
};

struct TurnResult {
    TurnStatus status = TurnStatus::Failed;
    std::string answer;
    std::string error;
    std::size_t observer_errors = 0;
    ExternalUsage external{};
    std::string file_report{};
    bool connection_failed = false;
    bool task_paused = false;
    bool publication_uncertain = false;
    bool save_failed = false;
    bool requires_resume = false;
    // The session at turn start can be detached if saving fails. Only a confirmed save has a revision.
    // 保存失败时可能解除本轮开始时的会话绑定。仅保存已确认时提供版本号。
    std::string session{};
    std::optional<std::uint64_t> saved_revision{};
    std::size_t checkpoint_id = 0;
    bool durable = false;
    std::vector<WorkerStatus> workers{};
    std::optional<WorkerMerge> worker_merge{};

    // A save failure still leaves a completed exchange in memory.
    // 保存失败时，内存中仍保留完整问答。
    bool answered() const { return status == TurnStatus::Completed || status == TurnStatus::SaveFailed; }
};

struct CompactionPreview {
    std::size_t eligible = 0;
    std::size_t keeping = 0;
    std::uint64_t estimated_tokens = 0;
    std::uint64_t estimated_saved_tokens = 0;
    bool semantic_eligible = false;
};

struct CompactionResult {
    std::size_t archived = 0;
    std::size_t remaining = 0;
    std::uint64_t saved_tokens = 0;
    SummaryStatus summary_status = SummaryStatus::None;
};

} // namespace mint（命名空间结束）
