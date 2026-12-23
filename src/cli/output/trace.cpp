#include "runtime/execution_trace.h"
#include "cli/display.h"
#include "status_text.h"

#include <algorithm>
#include <chrono>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace mint {
namespace {
using std::to_string;

std::string millis(std::chrono::microseconds time) {
    const auto us = time.count();
    return to_string(us / 1000) + "." + to_string(1000 + us % 1000).substr(1) + " ms";
}

const char* label(TurnStatus status) {
    switch (status) {
    case TurnStatus::Completed: return "completed";
    case TurnStatus::Cancelled: return "cancelled";
    case TurnStatus::Failed: return "failed";
    case TurnStatus::SaveFailed: return "answered, save failed";
    }
    return "unknown";
}

const char* label(ExecutionStatus status) {
    switch (status) {
    case ExecutionStatus::Succeeded: return "ok";
    case ExecutionStatus::Cancelled: return "cancelled";
    case ExecutionStatus::Failed: return "failed";
    }
    return "unknown";
}

std::string flags(const BudgetSnapshot& budget) {
    std::string text;
    if (budget.unconfirmed) text += "  unconfirmed=" + to_string(budget.unconfirmed);
    if (budget.overrun) text += "  over budget";
    return text;
}

std::string budget_line(const BudgetSnapshot& budget, std::uint64_t previous) {
    if (budget.unconfirmed) {
        const auto& held = budget.reserved;
        std::string text = "Budget  cached=n/a";
        if (budget.has_confirmed_usage())
            text += "  confirmed in=" + to_string(budget.input - held.input) +
                    " out=" + to_string(budget.output - held.output);
        return text + "  reserved in=" + to_string(held.input) + " out=" + to_string(held.output) +
               "  " + format_cost(budget) + flags(budget);
    }
    const auto cost = budget.nano_usd;
    const auto delta = cost >= previous ? "+" + format_usd(cost - previous) : "-" + format_usd(previous - cost);
    return "Budget  in=" + to_string(budget.input) + "  cached=" +
           (budget.cache_complete ? to_string(budget.cached) : "n/a") +
           "  out=" + to_string(budget.output) + "  " + delta + "  total " + format_usd(cost) + flags(budget);
}

std::string describe(const EventData& data, std::uint64_t& cost) {
    if (const auto* start = std::get_if<InferenceStarted>(&data))
        return "Inference " + to_string(start->step) + (start->answer_only ? "  answer only" : "  start");
    if (const auto* retry = std::get_if<InferenceRetry>(&data))
        return "Retry  attempt=" + to_string(retry->next_attempt) + "  delay_ms=" + to_string(retry->delay_ms) +
               (retry->status ? "  HTTP " + to_string(retry->status) : "  connection error");
    if (const auto* end = std::get_if<InferenceFinished>(&data))
        return "Inference " + to_string(end->step) + "  " + label(end->status) + "  " +
               millis(end->duration) + "  tools=" + to_string(end->tool_calls);
    if (const auto* note = std::get_if<SemanticSummaryFinished>(&data))
        return "Semantic summary  " + std::string(label(note->status)) + "  " +
               millis(note->duration) + "  " + format_cost(note->usage) + flags(note->usage);
    if (const auto* start = std::get_if<ToolStarted>(&data))
        return "Tool " + to_string(start->index) + "  " + start->name;
    if (const auto* end = std::get_if<ToolFinished>(&data))
        return "Tool " + to_string(end->index) + "  " + (end->reused ? "reused" : label(end->status)) +
               (end->duration ? "  " + millis(*end->duration) : "");
    if (const auto* update = std::get_if<BudgetUpdated>(&data))
        return budget_line(update->budget, std::exchange(cost, update->budget.nano_usd));
    if (const auto* plan = std::get_if<PlanUpdated>(&data))
        return "Plan  " + to_string(plan->completed) + "/" + to_string(plan->steps) + " completed" +
               (plan->active_step ? "  active=" + to_string(plan->active_step) : "") +
               (plan->blocked ? "  blocked=" + to_string(plan->blocked) : "");
    if (const auto* reads = std::get_if<ParallelReadsStarted>(&data))
        return "Parallel reads  workers=" + to_string(reads->workers);
    if (std::holds_alternative<ParallelSubagentsStarted>(data)) return "Parallel subagents";
    if (const auto* child = std::get_if<SubagentStarted>(&data))
        return child->external ? "External investigation started" : "Investigation started";
    if (const auto* child = std::get_if<SubagentFinished>(&data))
        return "Investigation complete  requests=" + to_string(child->requests) + "  tools=" + to_string(child->calls);
    return {};
}

} // namespace（匿名命名空间）

std::string format_trace(const TurnTrace& trace, bool summary_only) {
    if (trace.events.empty()) return {};
    const auto& last = trace.events.back();
    const auto* end = std::get_if<TurnFinished>(&last.data);
    if (!end) return {};
    const auto& budget = end->budget;
    std::string text = "Trace #" + to_string(trace.id) + "  " + label(end->status) + "  " +
                       millis(last.elapsed) + "  requests=" + to_string(budget.requests) +
                       "  " + format_cost(budget) + flags(budget);
    const auto& external = end->external;
    if (external.scheduled)
        text += "  External " + to_string(external.completed) + "/" + to_string(external.scheduled) +
                " reported  requests=" + to_string(external.requests) + "  tools=" + to_string(external.calls) +
                "  external fees excluded";
    text += '\n';
    if (summary_only) return text;

    // Sort a view by capture time. Retain delivery order for ties and leave the original trace intact.
    // 按采集时间排列视图。时间相同时保留投递顺序，不改动原始轨迹。
    std::vector<const RuntimeEvent*> timeline;
    timeline.reserve(trace.events.size());
    for (const auto& event : trace.events) timeline.push_back(&event);
    std::sort(timeline.begin(), timeline.end(), [](const auto* a, const auto* b) {
        return std::tie(a->elapsed, a->sequence) < std::tie(b->elapsed, b->sequence);
    });
    std::uint64_t cost = 0;
    for (const auto* event : timeline) {
        const auto line = describe(event->data, cost);
        if (line.empty()) continue;
        const auto time = "+" + millis(event->elapsed);
        if (time.size() < 14) text.append(14 - time.size(), ' ');
        text += time + (event->subagent_id ? "  Sub " + to_string(event->subagent_id) : "  Main ") +
                "  " + line + "\n";
    }
    if (trace.omitted) text += "  Events omitted: " + to_string(trace.omitted) + "\n";
    return text;
}

} // namespace mint（命名空间结束）
