#pragma once

#include "inference/usage.h"
#include "protocol/status.h"

#include <string>
#include <string_view>

namespace mint {

std::string format_usd(std::uint64_t nano_usd);
std::string format_cost(const BudgetSnapshot& usage);

inline std::string_view summary_outcome(SummaryStatus status) {
    switch (status) {
    case SummaryStatus::None: return "local excerpts only";
    case SummaryStatus::Updated: return "updated";
    case SummaryStatus::SkippedLimit: return "skipped (request limit)";
    case SummaryStatus::SkippedBudget: return "skipped (budget)";
    case SummaryStatus::SkippedStorage: return "skipped (session changed or unavailable)";
    case SummaryStatus::Failed: return "failed";
    case SummaryStatus::Invalid: return "invalid response";
    case SummaryStatus::Cancelled: return "cancelled";
    }
    return "unknown";
}

} // namespace mint（命名空间结束）
