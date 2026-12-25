#include "cli/display.h"
#include "output/status_text.h"

#include <cstdio>
#include <string>

namespace mint {

std::string format_usd(std::uint64_t nanos) {
    // Round the display up to microdollars. All comparisons use nanodollars.
    // 显示时向上取整到微美元，所有预算比较仍使用纳美元。
    const auto micros = nanos / 1000 + (nanos % 1000 != 0);
    char text[40];
    std::snprintf(text, sizeof(text), "$%llu.%06u",
                  static_cast<unsigned long long>(micros / 1000000),
                  static_cast<unsigned>(micros % 1000000));
    return text;
}

std::string format_cost(const BudgetSnapshot& usage) {
    const auto tag = [&](std::uint64_t amount) {
        if (usage.unpriced) return amount ? format_usd(amount) + " (incl. unpriced)" : std::string("unpriced");
        return format_usd(amount);
    };
    if (!usage.unconfirmed) return usage.unpriced && !usage.nano_usd ? std::string("unpriced") : "Est. " + tag(usage.nano_usd);
    std::string text;
    if (usage.has_confirmed_usage())
        text = "Confirmed est. " + tag(usage.nano_usd - usage.reserved.nano_usd) + "  ";
    return text + "Reserved " + tag(usage.reserved.nano_usd);
}

namespace {

std::string format_counts(const BudgetSnapshot& usage, const BudgetLimits& limits,
                          std::optional<std::size_t> max_steps = {}) {
    using std::to_string;
    const auto tokens = [&](const char* label, std::uint64_t total, std::uint64_t held, std::uint64_t limit) {
        std::string text;
        if (usage.unconfirmed && !held) text = "Confirmed ";
        else if (held && held == total) text = "Reserved ";
        text += label + to_string(total);
        if (max_steps) text += "/" + to_string(limit);
        if (held && held < total)
            text += " (" + to_string(total - held) + " confirmed + " + to_string(held) + " reserved)";
        return text;
    };
    std::string cache = "n/a";
    if (usage.cache_complete && usage.input) {
        const auto percent = (1000 * usage.cached + usage.input / 2) / usage.input;
        cache = to_string(usage.cached) + " (" + to_string(percent / 10) +
                "." + to_string(percent % 10) + "%)";
    }
    const bool detailed = max_steps && usage.unconfirmed;
    const auto gap = detailed ? "\n  " : "  ";
    std::string text = "Requests " + to_string(usage.requests);
    if (max_steps) text += "/" + to_string(*max_steps);
    if (detailed) text += "  [usage unconfirmed]";
    text += gap + tokens("Input ", usage.input, usage.reserved.input, limits.input) + "  Cached " + cache;
    text += (detailed && usage.has_confirmed_usage() ? gap : "  ") +
            tokens("Output ", usage.output, usage.reserved.output, limits.output);
    text += gap + format_cost(usage);
    if (max_steps) text += (usage.unconfirmed ? "  Limit " : "/") + format_usd(limits.nano_usd);
    else if (usage.unconfirmed) text += "  [usage unconfirmed]";
    return text;
}

} // namespace（匿名命名空间）

std::string format_usage(const TurnUsage& usage, std::size_t max_steps) {
    const auto& limits = usage.budget.limits();
    const auto children = usage.budget.requests(true);
    const auto summary = usage.budget.summary_snapshot();
    const bool breakdown = children || summary.requests;
    auto last_usage = (breakdown ? "Total" : usage.model) + "  " +
                      format_counts(usage.budget.snapshot(), limits, usage.step_limit.value_or(max_steps)) + "\n";
    if (breakdown)
        last_usage += "  Main " + usage.model + "  " + format_counts(usage.budget.role_snapshot(false), limits) + "\n";
    if (children) {
        if (!usage.children[1].empty()) {
            for (bool second : {false, true}) {
                const auto child = usage.budget.child_snapshot(second);
                if (!child.requests) continue;
                last_usage += std::string(second ? "  Subagent 2 " : "  Subagent 1 ") +
                              usage.children[second ? 1 : 0] + "  " + format_counts(child, limits) + "\n";
            }
        } else {
            last_usage += "  Subagent " + usage.children[0] + "  " +
                          format_counts(usage.budget.role_snapshot(true), limits) + "\n";
        }
        last_usage += "  Includes " + std::to_string(children) +
                      (children == 1 ? " subagent request.\n" : " subagent requests.\n");
    }
    if (summary.requests) {
        last_usage += "  Summary (included)  " + format_counts(summary, limits);
        if (summary.overrun) last_usage += "  [over limit]";
        last_usage += '\n';
    }
    if (usage.summary_status != SummaryStatus::None) {
        last_usage += "  Semantic summary  ";
        last_usage += summary_outcome(usage.summary_status);
        if (usage.summary_status != SummaryStatus::Updated) last_usage += ". Local excerpts kept.";
        last_usage += '\n';
    }
    if (usage.context.removed || usage.context.unavailable || usage.context.archived || usage.context.calibrated_requests)
        last_usage += format_context(usage.context) + "\n";
    return last_usage;
}

} // namespace mint（命名空间结束）
