#pragma once

#include "inference/usage.h"
#include "runtime/event.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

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

struct TurnResult {
    TurnStatus status = TurnStatus::Failed;
    std::string answer;
    std::string error;
    std::size_t observer_errors = 0;
    ExternalUsage external{};
    std::string file_report{};
    bool connection_failed = false;
    bool task_paused = false;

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
