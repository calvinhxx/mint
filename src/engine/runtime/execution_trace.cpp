#include "runtime/execution_trace.h"
#include "core/text.h"

#include <string_view>
#include <utility>
#include <variant>

namespace mint {
namespace {

bool safe_name(std::string_view name) {
    return !name.empty() && name.size() <= 128 && name.find_first_of("\r\n\t") == name.npos &&
           is_text(name) && !unsafe_display(name);
}

} // namespace（匿名命名空间）

void ExecutionTrace::operator()(const RuntimeEvent& event) {
    if (std::holds_alternative<TurnStarted>(event.data)) {
        active_ = {event.turn_id, {event}};
        return;
    }
    if (active_.events.empty() || active_.id != event.turn_id) return;

    // Reserve the last slot for the terminal status and final budget, even on overflow.
    // 即使事件数量超限，也为结束状态和最终预算保留最后一个位置。
    if (std::holds_alternative<TurnFinished>(event.data)) {
        active_.events.push_back(event);
        turns_.push_back(std::exchange(active_, {}));
        if (turns_.size() > max_turns) turns_.pop_front();
    } else if (active_.events.size() >= max_events - 1) {
        ++active_.omitted;
    } else if (const auto* tool = std::get_if<ToolStarted>(&event.data); tool && !safe_name(tool->name)) {
        active_.events.push_back({event.turn_id, event.sequence, event.subagent_id,
                                  ToolStarted{tool->step, tool->index, "unknown"}, event.elapsed});
    } else {
        active_.events.push_back(event);
    }
}

const TurnTrace* ExecutionTrace::find(std::uint64_t id) const {
    for (const auto& turn : turns_)
        if (turn.id == id) return &turn;
    return nullptr;
}

void ExecutionTrace::clear() {
    active_ = {};
    turns_.clear();
}

} // namespace mint（命名空间结束）
