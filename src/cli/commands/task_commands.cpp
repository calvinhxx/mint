#include "cli/conversation.h"
#include "build_info.h"
#include "cli/console.h"
#include "cli/display.h"
#include "cli/json_events.h"
#include "runtime/agent_runtime.h"
#include "slash_commands.h"

#include <stdexcept>

namespace mint {
namespace {
using console::print;
} // namespace（匿名命名空间）

bool Conversation::planning() const {
    return plan_only_ || runtime_.state().session.awaiting_approval();
}

void Conversation::plan_command(std::string_view argument, bool stream) {
    const auto& session = runtime_.state().session;
    const auto [verb, flags] = split_command(argument);
    if (argument.empty()) {
        if (!session.plan().empty() || !session.awaiting_approval()) print(stderr, session.plan().render());
        if (session.awaiting_approval())
            print(stderr, "Proposal\n" + session.history().back().content + "\nUse /plan approve to execute.\n");
    } else if (argument == "on") {
        if (host_.extensions.run_hook) throw std::runtime_error("Start plan mode without command hooks.");
        plan_only_ = true;
        print(stderr, "Plan mode on. Research only. Submit a task to draft a proposal.\n");
    } else if (verb == "approve") {
        if (!session.awaiting_approval()) throw std::runtime_error("No proposal awaiting approval.");
        if (host_.extensions.run_hook) throw std::runtime_error("Review the proposal in a session without command hooks.");
        // Parse optional explicit capability flags without blocking bare /plan approve in TTY or automated runs.
        // 解析可选的显式权限参数，避免裸 /plan approve 在交互终端或自动化测试中阻塞提示。
        bool want_edit = false;
        bool want_shell = false;
        std::string_view rest = flags;
        while (!rest.empty()) {
            const auto [token, tail] = split_command(rest);
            if (token == "--edit") want_edit = true;
            else if (token == "--shell") want_shell = true;
            else throw std::runtime_error("Use /plan approve [--edit] [--shell].");
            rest = tail;
        }
        if (want_edit || want_shell) {
            if (!host_.permissions.set_capability || host_.permissions.serving ||
                !console::is_terminal(stdin) || !console::is_terminal(stderr))
                throw std::runtime_error("Enable --edit or --shell at startup outside interactive TTY chat.");
            if (want_edit) {
                if constexpr (!build::edit) throw std::runtime_error("File edits are unavailable in this build.");
                host_.permissions.set_capability("edit", true);
                print(stderr, "File edits enabled.\n");
            }
            if (want_shell) {
                if constexpr (!build::shell) throw std::runtime_error("Shell commands are unavailable in this build.");
                host_.permissions.set_capability("shell", true);
                print(stderr, "Shell commands enabled.\n");
            }
        } else if (host_.permissions.capability_enabled) {
            const bool edit_on = host_.permissions.capability_enabled("edit");
            const bool shell_on = host_.permissions.capability_enabled("shell");
            if (!edit_on || !shell_on) {
                print(stderr, "Executing approved plan with current permissions (use /permissions or /plan approve --edit --shell to enable).\n");
            }
        }
        plan_only_ = false;
        run_turn("Implement the approved proposal for my preceding request. Verify the result.", stream,
                 false, Output::Terminal, TaskMode::Approve);
    } else if (argument == "off") {
        runtime_.dismiss_proposal();
        plan_only_ = false;
        print(stderr, "Plan mode off. No task started.\n");
    } else if (argument == "clear") {
        print(stderr, runtime_.clear_plan() ? "Plan cleared. Conversation history kept.\n" : "No plan.\n");
    } else throw std::runtime_error("Use /plan, /plan on, /plan approve [--edit] [--shell], /plan off or /plan clear.");
}

bool Conversation::continue_task(bool stream, bool json) {
    const auto& task = runtime_.state().session.paused();
    if (!task || (planning() && !task->plan_only)) {
        const std::string error = task ? "Leave plan mode before continuing execution." : "No interrupted task.";
        if (json) write_json_line(stdout, format_json_error(error));
        else print(stderr, error + "\n");
        return false;
    }
    if (durable_ || task->durable) reset_grants();
    if (!json && !task->workers.empty() && !runtime_.models().child())
        print(stderr, "Continuing with worker IDs and states only. Add --delegate at startup to use reports or launch workers.\n");
    return run_turn(task->question, stream, true, json ? Output::Json : Output::Terminal, TaskMode::Continue);
}

void Conversation::continue_command(std::string_view argument, bool stream) {
    const auto& task = runtime_.state().session.paused();
    if (argument.empty()) continue_task(stream);
    else if (!task) print(stderr, "No interrupted task.\n");
    else if (argument == "show") {
        print(stderr, task->question + "\n" + task->plan.render() + format_task_progress(runtime_.state()));
    } else if (argument == "clear") {
        runtime_.discard_paused_task();
        print(stderr, "Interrupted task cleared. Files unchanged.\n");
    } else throw std::runtime_error("Use /continue, /continue show or /continue clear.");
}

} // namespace mint（命名空间结束）
