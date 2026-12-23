#include "cli/conversation.h"
#include "cli/console.h"
#include "cli/display.h"
#include "output/status_text.h"
#include "slash_commands.h"
#include "runtime/agent_runtime.h"

#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace mint {

void Conversation::show_summary(bool preview) const {
    const auto& summary = runtime_.state().session.summary();
    if (summary.empty()) {
        if (summary.exchanges())
            console::print(stderr, "Archived exchanges  " + std::to_string(summary.exchanges()) +
                                   "  Count only. No text retained.\n");
        else if (preview) console::print(stderr, "No stored summary.\n");
        return;
    }
    const auto text = summary.render();
    const auto& semantic = summary.semantic();
    auto status = "Stored summary  " + std::to_string(summary.exchanges()) +
                  (summary.exchanges() == 1 ? " older exchange  " : " older exchanges  ") +
                  std::to_string(text.size() + semantic.size()) + " bytes  ";
    if (history_limit_) status += "Excluded by /context keep";
    else if (semantic_summary_ || semantic.empty()) status += "Eligible for replay";
    else status += "Local excerpts only";
    if (!semantic.empty() && !preview)
        status += "\n  Model-generated through exchange " + std::to_string(summary.semantic_through()) +
                  "  " + std::to_string(semantic.size()) + " bytes";
    if (preview) {
        if (!text.empty()) status += "\n--- Local excerpts ---\n" + text;
        if (!semantic.empty()) {
            if (!status.ends_with('\n')) status += '\n';
            status += "--- Semantic summary (model-generated) through exchange " +
                      std::to_string(summary.semantic_through()) + " ---\n" + semantic;
        }
        if (!status.ends_with('\n')) status += '\n';
        status += "--- End of summary ---\n";
    } else {
        status += "  /context summary to review\n";
    }
    console::print(stderr, status);
}

void Conversation::context_command(std::string_view argument) {
    constexpr auto max_pairs = Session::max_exchanges;
    if (argument == "summary") {
        show_summary(true);
        return;
    }
    if (argument == "forget") {
        const auto& summary = runtime_.state().session.summary();
        const bool count_only = summary.empty() && summary.exchanges();
        if (!runtime_.clear_summary()) console::print(stderr, "No stored summary.\n");
        else console::print(stderr, count_only ? "Archived exchange count cleared. Recent history and plan kept.\n"
                                              : "Stored summary cleared. Recent history and plan kept.\n");
        return;
    }
    const auto [verb, value] = split_command(argument);
    if (verb == "compact") {
        if (!value.empty() && value != "preview")
            throw std::invalid_argument("Use /context compact or /context compact preview.");
        const bool semantic = semantic_summary_ && !history_limit_;
        if (value == "preview") {
            const auto preview = runtime_.preview_compaction(semantic);
            if (!preview.eligible) {
                console::print(stderr, "Nothing to compact (need at least 2 completed exchanges).\n");
                return;
            }
            console::print(stderr, "Compact preview  Eligible " + std::to_string(preview.eligible) +
                           (preview.eligible == 1 ? " exchange" : " exchanges") +
                           "  Keep " + std::to_string(preview.keeping) +
                           "  Est. tokens " + std::to_string(preview.estimated_tokens) +
                           "  Est. saved " + std::to_string(preview.estimated_saved_tokens) +
                           "  Semantic summary " + (preview.semantic_eligible ? "yes (1 request)\n" : "no (0 requests)\n"));
            return;
        }
        console::TurnInterrupt guard;
        const auto result = runtime_.compact_now(semantic, console::TurnInterrupt::cancelled);
        if (!result.archived) {
            console::print(stderr, "Nothing to compact (need at least 2 completed exchanges).\n");
            return;
        }
        console::print(stderr, "Compacted " + std::to_string(result.archived) +
                       (result.archived == 1 ? " exchange" : " exchanges") +
                       "  Kept " + std::to_string(result.remaining) +
                       "  Est. saved " + std::to_string(result.saved_tokens) + " tokens" +
                       (semantic ? "  Semantic summary " + std::string(summary_outcome(result.summary_status)) + "\n" : "\n"));
        return;
    }
    if (verb == "mode" && (value == "semantic" || value == "local")) {
        semantic_summary_ = value == "semantic";
    } else if (argument == "reset") {
        history_limit_.reset();
    } else if (!argument.empty()) {
        if (verb != "keep" || value.empty())
            throw std::invalid_argument("Use /context, /context summary, /context compact [preview], /context forget, "
                                        "/context mode local|semantic, /context keep N or /context reset.");
        std::size_t count = 0;
        const auto* end = value.data() + value.size();
        const auto [next, error] = std::from_chars(value.data(), end, count);
        if (error != std::errc{} || next != end || count > max_pairs)
            throw std::invalid_argument("Expected a history limit from 0 to " + std::to_string(max_pairs) + ".");
        history_limit_ = count;
    }
    const auto& session = runtime_.state().session;
    const auto available = session.history().size() / 2;
    const auto policy = runtime_.models().window_policy();
    const auto& last = runtime_.last_usage();
    const auto active_plan = (!history_limit_ || *history_limit_ > 0) &&
                             !session.plan().empty() && !session.plan().complete();
    console::print(stderr, "History " + std::to_string(available) + (available == 1 ? " exchange" : " exchanges") +
                   "  Target " + std::to_string(runtime_.models().context_target()) + " bytes\n" +
                   "Window " + std::to_string(policy.window) + (policy.fallback ? " tokens (fallback)" : " tokens") +
                   "  Output reserve " + std::to_string(policy.reserve) +
                   "  Usable input " + std::to_string(policy.capacity) + "\n" +
                   "Auto compaction  Trigger " + std::to_string(policy.trigger) + " (80%)  Target " +
                   std::to_string(policy.target) + " (50%) tokens\n" +
                   "Last main request  " + (last ? format_context(last->context) : format_context({})) + "\n");
    if (last)
        for (const auto& source : last->context.project_sources)
            console::print(stderr, "  " + source + "\n");
    const auto replay = std::min(history_limit_.value_or(available), available);
    const auto selection = history_limit_ ? " (limit " + std::to_string(*history_limit_) + ")" : " (auto)";
    console::print(stderr, "Next question  Replay " + std::to_string(replay) + selection + "  Previous plan " +
                   (active_plan ? "yes\n" : "no\n"));
    if (!semantic_summary_) {
        console::print(stderr, "Summary mode  local  No extra model calls\n");
    } else if (history_limit_) {
        console::print(stderr, "Summary mode  semantic  Paused by /context keep until /context reset\n");
    } else {
        console::print(stderr, "Summary mode  semantic  At most one extra request per automatic compaction.\n"
                               "  Summary costs count toward the question and run limits. See /budget.\n");
    }
    show_summary();
    console::print(stderr, project_.describe());
}

} // namespace mint（命名空间结束）
