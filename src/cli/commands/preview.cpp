#include "cli/conversation.h"
#include "commands/model_controller.h"
#include "cli/console.h"
#include "cli/display.h"
#include "core/text.h"
#include "runtime/agent_runtime.h"

#include <algorithm>
#include <stdexcept>

namespace mint {

void Conversation::preview_command(std::string_view argument) {
    console::TurnInterrupt guard;
    const auto& session = runtime_.state().session;
    const auto retained = session.history().size() / 2;
    const auto count = std::min(retained, history_limit_.value_or(retained));
    const auto expanded = host_.workspace.expand_mentions && !argument.empty()
        ? host_.workspace.expand_mentions(std::string(argument), console::TurnInterrupt::cancelled)
        : std::string(argument);
    std::string report = "Local preview · no model, network or hooks\n";
    report += "Model  " + models_->model_label() + "  ·  up to " +
              std::to_string(count) + " recent exchanges  ·  summary " +
              (history_limit_ || session.summary().empty() ? "excluded" : "eligible") + "\n";
    if (project_.enabled && project_.start) report += project_.describe();
    if (session.awaiting_approval()) report += "Pending proposal · plan review only\n";
    if (!session.plan().empty() && !session.plan().complete() && count)
        report += "Plan  " + session.plan().summary() + "\n";
    for (const auto& name : active_skills_) report += "Skill  " + name + "\n";
    for (const auto& file : draft_.attachments)
        report += "Attachment  " + file.filename + "  " + file.mime_type + "  " +
                  std::to_string(file.raw_bytes) + " bytes\n";
    if (!draft_.feedback.empty()) report += "Review notes\n" + draft_.feedback;
    if (!expanded.empty()) {
        report += "Expanded prompt  " + std::to_string(expanded.size()) + " bytes\n";
        report += truncate_utf8(clean_output(expanded), 32 * 1024, "\n[preview truncated]") + "\n";
    }
    report += "URLs are not fetched here. Web policy  " + web_status() + "\n";
    if (!display_.screen().page("Context preview", report)) console::print(stderr, report);
}

} // namespace mint（命名空间结束）
