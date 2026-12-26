#include "cli/conversation.h"
#include "cli/console.h"
#include "cli/display.h"
#include "commands/model_controller.h"
#include "inference/model_catalog.h"
#include "input/input_editor.h"
#include "runtime/agent_runtime.h"
#include "output/status_text.h"

#include <exception>
#include <utility>

namespace mint {
using console::print;

int Conversation::chat() {
    bool stream = console::is_terminal(stdout);
    const auto& model = runtime_.models();
    models_->load_preferences();
    const auto& state = runtime_.state();
    const auto* child = model.child();
    const auto* second = model.second_child();
    print(stderr, "Mint · " + models_->model_label() + " · " + mode_label() +
                  " · " + web_status() +
                  (child ? (runtime_.worker_edits() ? " · isolated worker edits (" : " · read-only subagents enabled (") + child->model +
                           (second ? ", " + second->model + " · parallel" : "") + ")\n" : "\n") +
                  "/help  /model  /reasoning  /models  /doctor  /usage  /budget  /plan  /trace  /exit  ·  Ctrl+C to cancel\n");
    if (host_.permissions.approve_undo &&
        (!host_.permissions.capability_enabled || host_.permissions.capability_enabled("edit")))
        print(stderr, "File edits  /checkpoints  /diff  /undo  ·  /save NAME to keep checkpoints across restarts\n");
    if (project_.enabled && project_.start)
        print(stderr, "Models receive AGENTS.md along accessed paths.  /instructions off  /context\n");
    if (runtime_.run_usage().limit_nano_usd) print(stderr, format_run_usage(runtime_.run_usage()));
    if (planning()) print(stderr, "Plan mode · read-only. Use /plan approve after reviewing a proposal.\n");
    interactive_queue_ = console::can_queue_input();
    if (interactive_queue_)
        print(stderr, "While working  /steer TEXT  /queue TEXT  /drop  /pause  /go  /cancel\n");
    if (interactive_queue_ && child)
        print(stderr, "Subagents  /tasks  /cancel ID\n");
    InputHistory inputs;
    std::vector<std::string> persisted;
    if (host_.preferences.load_input_history) {
        persisted = host_.preferences.load_input_history();
        inputs.load(persisted);
    }
    std::string line;
    bool first = true;
    while (true) {
        if (!first) print(stderr, "\n");
        if (display_.screen().active()) {
            std::string title = "Mint · " + models_->model_label() + " · " + mode_label() +
                                (active_agent_.empty() ? "" : " · @" + active_agent_) +
                                " · " + (!state.title.empty() ? state.title :
                                           state.name.empty() ? "anonymous" : state.name);
            std::string status = std::to_string(state.session.history().size() / 2) + " turns · " +
                                 format_cost(runtime_.run_usage().budget);
            if (const auto& last = runtime_.last_usage(); last && last->model == model.primary().model) {
                const auto window = model.window_policy();
                if (window.capacity && last->context.occupancy)
                    status += " · ctx " + std::to_string(100 * last->context.occupancy / window.capacity) + "%";
            }
            if (!draft_.attachments.empty()) status += " · " + std::to_string(draft_.attachments.size()) +
                " attached · " + draft_.attachments.front().filename;
            if (!draft_.feedback.empty()) status += " · review notes";
            if (!draft_.followups.empty()) status += " · queued " + std::to_string(draft_.followups.size());
            status += " · /timeline · /view tools · /help";
            display_.screen().frame(title, status);
        } else if (!first && draft_.followups.empty() && console::supports_color(stderr)) {
            show_status(false);
        }
        const auto mode = display_.mode();
        auto prefix = planning() ? "[plan] " : mode.empty() ? std::string{} : "[" + mode + "] ";
        if (!state.name.empty()) prefix += "[" + state.name + "] ";
        if (!draft_.followups.empty()) {
            line = std::move(draft_.followups.front());
            draft_.followups.pop_front();
            print(stderr, "Queued question · " + std::to_string(draft_.followups.size()) + " remaining\n");
        } else if (!read_prompt(prefix, inputs, line, first, display_.screen().active(),
                                host_.workspace.complete_paths, host_.workspace.edit_in_external_editor)) break;
        first = false;
        const auto start = line.find_first_not_of(" \t\r\n");
        if (start == std::string::npos) continue;
        const auto command = std::string_view(line).substr(start, line.find_last_not_of(" \t\r\n") - start + 1);
        if (command.front() == '/' && command.find('\n') != command.npos) {
            print(stderr, "Use one slash command per submission.\n");
            continue;
        }
        inputs.remember(line);
        if (host_.preferences.append_input_history) host_.preferences.append_input_history(line);
        if (command.front() == '!') {
            auto shell_cmd = command.substr(1);
            while (!shell_cmd.empty() && (shell_cmd.front() == ' ' || shell_cmd.front() == '\t'))
                shell_cmd.remove_prefix(1);
            if (shell_cmd.empty()) {
                print(stderr, "Use !CMD to run a local shell command.\n");
            } else if (planning()) {
                print(stderr, "Plan mode is read-only. Exit plan mode before running !commands.\n");
            } else if (!host_.workspace.run_shell_command ||
                       (host_.permissions.capability_enabled && !host_.permissions.capability_enabled("shell"))) {
                print(stderr, "Shell commands disabled. Restart with --shell or run /permissions shell on to run !commands.\n");
            } else {
                try {
                    console::TurnInterrupt guard;
                    const auto output = host_.workspace.run_shell_command(std::string(shell_cmd),
                                                                          console::TurnInterrupt::cancelled);
                    if (!output.empty()) {
                        print(stderr, output);
                        if (!output.ends_with('\n')) print(stderr, "\n");
                    }
                } catch (const std::exception& error) {
                    print(stderr, std::string("mint: ") + error.what() + '\n');
                }
            }
            continue;
        }
        if (command.front() != '/') {
            ask(std::move(line), stream);
            continue;
        }
        try {
            const auto effect = dispatch_command(command, stream);
            if (effect == CommandEffect::Exit) break;
            if (effect == CommandEffect::ClearHistory) inputs.clear();
        } catch (const std::exception& error) {
            print(stderr, std::string("mint: ") + error.what() + '\n');
        }
    }
    return 0;
}

} // namespace mint（命名空间结束）
