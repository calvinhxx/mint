#include "runtime/agent_runtime.h"
#include "core/cancellation.h"
#include "monitor.h"
#include "operation.h"
#include "semantic_summary.h"

#include <algorithm>
#include <chrono>
#include <span>
#include <utility>

namespace mint {
namespace {

bool summary_available(const ModelRouter& models, const RunUsage& usage) {
    const auto balance = usage.remaining_nano_usd();
    return models.primary().price.free() || (models.limits().summary_nano_usd && (!balance || *balance));
}

std::uint64_t tokens(std::span<const Message> history, const ConversationSummary& summary) {
    return history_tokens(history) + estimate_tokens(summary.render().size() + summary.semantic().size());
}

std::uint64_t saved_tokens(std::uint64_t before, std::uint64_t after) {
    return before > after ? before - after : 0;
}

// Capture the retiring pairs before archiving. A failed model note still leaves the local excerpts.
// 先收集即将归档的问答。即使模型摘要失败，也保留本地摘录。
std::optional<Turn> archive_batch(Session& session, std::size_t count, bool semantic,
                                  const std::function<bool()>& cancelled) {
    std::optional<Turn> request;
    if (semantic && count)
        request = prepare_summary_turn(session.summary(), std::span(session.history()).first(2 * count), cancelled);
    session.archive(count);
    return request;
}

} // namespace（匿名命名空间）

CompactionPreview AgentRuntime::preview_compaction(bool semantic) const {
    const auto& session = state_.session;
    const auto history = std::span(session.history());
    const auto pairs = history.size() / 2;
    const auto before = tokens(history, session.summary());
    if (pairs < 2) return {0, pairs, before, 0, false};

    auto projected = session.summary();
    projected.add_exchanges(history.first(history.size() - 2));
    const auto saved = saved_tokens(before, tokens(history.last(2), projected));
    return {pairs - 1, 1, before, saved, semantic && summary_available(models_, run_usage_)};
}

CompactionResult AgentRuntime::compact_now(bool semantic, const std::function<bool()>& cancelled) {
    const RuntimeOperation operation(busy_);
    check_cancelled(cancelled);
    const auto& session = state_.session;
    const auto pairs = session.history().size() / 2;
    if (pairs < 2) return {0, pairs};
    if (!state_.name.empty()) repository().check_current(state_);

    auto next = state_;
    const auto request = archive_batch(next.session, pairs - 1,
                                       semantic && summary_available(models_, run_usage_), cancelled);
    const auto saved = saved_tokens(tokens(session.history(), session.summary()),
                                    tokens(next.session.history(), next.session.summary()));
    CompactionResult result{pairs - 1, 1, saved};
    if (request) {
        TurnBudget budget(models_.limits(), run_usage_.remaining_nano_usd());
        result.summary_status = update_summary(models_, budget, next.session, *request);
        const auto spent = budget.summary_snapshot();
        run_usage_.budget += spent;
        run_usage_.summaries += spent;
    } else if (semantic) result.summary_status = SummaryStatus::SkippedBudget;
    commit_session_change(std::move(next));
    last_usage_.reset();
    return result;
}

void AgentRuntime::compact_after_turn(const TurnOptions& options) {
    auto& usage = *last_usage_;
    auto& report = usage.context;
    auto& session = state_.session;
    const auto history = std::span(session.history());
    if (history.empty()) return;
    std::size_t pressure = 0;
    if (options.include_summary && options.history_limit >= Session::max_exchanges) {
        // Count durable content only. Temporary tools and child work are absent from the next request.
        // 只计算持久内容。临时工具回放和子代理工作不会出现在下一轮请求中。
        auto input = report.initial_input.value_or(estimate_tokens(report.initial_bytes));
        if (!report.initial_input && !report.initial_bytes)
            input = history_tokens(history.first(history.size() - 1));
        report.occupancy = input + estimate_tokens(report.initial_removed) + history_tokens(history.last(1));
        pressure = archive_count(history, models_.window_policy(), report.occupancy, session.summary().exchanges() != 0);
    }
    // Storage pressure alone never triggers a paid summary.
    // 只有存储压力时，不触发付费摘要。
    const auto count = std::max(pressure, storage_archive_count(history));
    if (!count) return;
    const auto request = archive_batch(session, count, pressure && options.semantic_summary, options.cancelled);
    report.archived = count;
    if (!request) return;
    const auto consumed = usage.budget.snapshot().requests + monitor_->external.requests;
    if (consumed >= options.step_limit(max_steps())) {
        usage.summary_status = SummaryStatus::SkippedLimit;
        return;
    }
    // A concurrent writer may have advanced the snapshot during the main request.
    // 主请求期间其他进程可能已更新存档，避免在已知冲突时付费生成摘要。
    if (!state_.name.empty()) {
        try {
            repository().check_current(state_);
        } catch (...) {
            usage.summary_status = SummaryStatus::SkippedStorage;
            return;
        }
    }
    const auto start = std::chrono::steady_clock::now();
    usage.summary_status = update_summary(models_, usage.budget, session, *request);
    const auto spent = usage.budget.summary_snapshot();
    if (!spent.requests) return;
    auto status = ExecutionStatus::Failed;
    if (usage.summary_status == SummaryStatus::Updated) status = ExecutionStatus::Succeeded;
    if (usage.summary_status == SummaryStatus::Cancelled) status = ExecutionStatus::Cancelled;
    const auto duration = std::chrono::steady_clock::now() - start;
    monitor_->summary_finished({status, spent, std::chrono::duration_cast<std::chrono::microseconds>(duration)});
}

} // namespace mint（命名空间结束）
