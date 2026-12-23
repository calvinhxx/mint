#include "cli/conversation.h"
#include "cli/console.h"
#include "cli/json_events.h"
#include "runtime/agent_runtime.h"

#include <stdexcept>

namespace mint {
using console::print;

bool Conversation::planning() const {
    return plan_only_ || runtime_.state().session.awaiting_approval();
}

void Conversation::plan_command(std::string_view argument, bool stream) {
    const auto& session = runtime_.state().session;
    if (argument.empty()) {
        if (!session.plan().empty() || !session.awaiting_approval()) print(stderr, session.plan().render());
        if (session.awaiting_approval())
            print(stderr, "Proposal\n" + session.history().back().content + "\nUse /plan approve to execute.\n");
    } else if (argument == "on") {
        if (host_.run_hook) throw std::runtime_error("Start plan mode without command hooks.");
        plan_only_ = true;
        print(stderr, "Plan mode on. Research only. Submit a task to draft a proposal.\n");
    } else if (argument == "approve") {
        if (!session.awaiting_approval()) throw std::runtime_error("No proposal awaiting approval.");
        if (host_.run_hook) throw std::runtime_error("Review the proposal in a session without command hooks.");
        plan_only_ = false;
        run_turn("Implement the approved proposal for my preceding request. Verify the result.", stream,
                 false, Output::Terminal, TaskMode::Approve);
    } else if (argument == "off") {
        runtime_.dismiss_proposal();
        plan_only_ = false;
        print(stderr, "Plan mode off. No task started.\n");
    } else if (argument == "clear") {
        print(stderr, runtime_.clear_plan() ? "Plan cleared. Conversation history kept.\n" : "No plan.\n");
    } else throw std::runtime_error("Use /plan, /plan on, /plan approve, /plan off or /plan clear.");
}

bool Conversation::continue_task(bool stream, bool json) {
    const auto& task = runtime_.state().session.paused();
    if (!task || (planning() && !task->plan_only)) {
        const std::string error = task ? "Leave plan mode before continuing execution." : "No interrupted task.";
        if (json) write_json_line(stdout, format_json_error(error));
        else print(stderr, error + "\n");
        return false;
    }
    return run_turn(task->question, stream, true, json ? Output::Json : Output::Terminal, TaskMode::Continue);
}

void Conversation::continue_command(std::string_view argument, bool stream) {
    const auto& task = runtime_.state().session.paused();
    if (argument.empty()) continue_task(stream);
    else if (!task) print(stderr, "No interrupted task.\n");
    else if (argument == "show") {
        print(stderr, task->question + "\n" + task->plan.render() +
                      "Tools succeeded=" + std::to_string(task->succeeded) + " failed=" + std::to_string(task->failed) +
                      " prior actions=" + std::to_string(task->actions.size()) + "\n");
    } else if (argument == "clear") {
        runtime_.discard_paused_task();
        print(stderr, "Interrupted task cleared. Files unchanged.\n");
    } else throw std::runtime_error("Use /continue, /continue show or /continue clear.");
}

} // namespace mint（命名空间结束）
