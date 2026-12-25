#include "cli/display.h"
#include "status_text.h"
#include "runtime/result.h"

#include <algorithm>

namespace mint {
namespace {

// Preserve nanodollars when needed. Rounding the remaining balance up would overstate it.
// 必要时保留纳美元精度，避免向上取整高估剩余额度。
std::string usd(std::uint64_t amount) {
    const auto tail = amount % 1000;
    auto text = format_usd(amount - tail);
    if (tail) text += std::to_string(1000 + tail).substr(1);
    return text;
}

std::string cost_or_unpriced(std::uint64_t amount, bool unpriced) {
    if (unpriced) return amount ? usd(amount) + " (incl. unpriced)" : std::string("unpriced");
    return usd(amount);
}

} // namespace（匿名命名空间）

std::string format_run_usage(const RunUsage& run) {
    const auto& total = run.budget;
    auto text = "Run  " + std::to_string(total.requests) + (total.requests == 1 ? " request" : " requests");
    text += total.unconfirmed ? "  Total incl. reservations " : "  Est. ";
    text += cost_or_unpriced(total.nano_usd, total.unpriced);
    if (total.unconfirmed) {
        text += "\n  ";
        if (total.has_confirmed_usage())
            text += "Confirmed est. " + cost_or_unpriced(total.nano_usd - total.reserved.nano_usd, total.unpriced) + "  ";
        text += "Reserved " + cost_or_unpriced(total.reserved.nano_usd, total.unpriced) + "  (" +
                std::to_string(total.unconfirmed) + " unconfirmed)";
    }
    if (const auto remaining = run.remaining_nano_usd()) {
        text += "\n  Remaining " + usd(*remaining) + " of " + usd(*run.limit_nano_usd) + " (MINT_RUN_USD)";
        if (total.unpriced) text += "  [incl. unpriced]";
        if (total.nano_usd > *run.limit_nano_usd) text += "  [over limit]";
    } else {
        text += "  No run limit";
    }
    const auto& summaries = run.summaries;
    if (summaries.requests) {
        text += "\n  Summaries (included)  Requests " + std::to_string(summaries.requests);
        if (!summaries.unconfirmed || summaries.has_confirmed_usage()) {
            text += summaries.unconfirmed ? "  Confirmed est. " : "  Est. ";
            text += cost_or_unpriced(summaries.nano_usd - summaries.reserved.nano_usd, summaries.unpriced);
        }
        if (summaries.unconfirmed)
            text += "  Reserved " + cost_or_unpriced(summaries.reserved.nano_usd, summaries.unpriced) +
                    "  (" + std::to_string(summaries.unconfirmed) + " unconfirmed)";
    }
    return text + "\n";
}

std::string format_budget(const RunUsage& run, const BudgetLimits& limits, std::size_t max_steps) {
    const auto& total = run.budget;
    const auto next = std::min(limits.nano_usd, run.remaining_nano_usd().value_or(limits.nano_usd));
    auto text = format_run_usage(run);
    text += "  Input " + std::to_string(total.input) + "  Cached " +
            (total.cache_complete ? std::to_string(total.cached) : "n/a") +
            "  Output " + std::to_string(total.output);
    if (total.unconfirmed) text += "  (includes reservations)";
    text += "\nPer question  " + usd(limits.nano_usd) +
            "  Requests " + std::to_string(max_steps) +
            "  Input " + std::to_string(limits.input) + "  Output " + std::to_string(limits.output) + "\n";
    text += "  Per semantic summary when enabled  " + usd(limits.summary_nano_usd) + " (MINT_SUMMARY_USD)\n";
    if (!next) text += "Only zero-cost requests can proceed.\n";
    else if (next < limits.nano_usd) text += "Next question limited to " + usd(next) + ".\n";
    return text;
}

std::string format_context(const ContextReport& report) {
    if (report.unavailable) return "Context report unavailable.";
    if (!report.bytes) return "No request prepared.";
    auto text = "Context " + std::to_string(report.bytes) + " bytes  Removed " + std::to_string(report.removed) +
                " bytes  Tool results shortened " + std::to_string(report.shortened) +
                "  Exchanges omitted " + std::to_string(report.omitted) + "  Replayed " + std::to_string(report.replayed);
    if (report.calibrated_requests)
        text += "\nMeasured input prefix  " + std::to_string(report.calibrated_requests) +
                (report.calibrated_requests == 1 ? " request" : " requests") +
                "  Last input reservation " + std::to_string(report.last_input_estimate) + " tokens";
    if (report.project_bytes)
        text += "\nProject  AGENTS.md  " + std::to_string(report.project_bytes) + " bytes  User context +" +
                std::to_string(report.project_wire_bytes) + " bytes encoded";
    if (report.summary_entries || report.semantic_included || report.semantic_omitted)
        text += "\nConversation summary  " + std::to_string(report.summary_included) + "/" +
                std::to_string(report.summary_entries) + " excerpts  +" + std::to_string(report.summary_wire_bytes) +
                " bytes encoded";
    if (report.semantic_included) text += "  Semantic note included";
    if (report.semantic_omitted) text += "  Semantic note omitted (space)";
    if (report.final_input && report.final_output)
        text += "\nLast main request reported  Input " + std::to_string(*report.final_input) +
                "  Output " + std::to_string(*report.final_output) + " tokens";
    if (report.occupancy)
        text += "\nConversation  " + std::to_string(report.occupancy) +
                (report.initial_input ? " tokens (based on reported input)" : " tokens (estimated)");
    if (report.archived) text += "  Archived " + std::to_string(report.archived) + " exchanges";
    return text;
}

} // namespace mint（命名空间结束）
