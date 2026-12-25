#include "cli/conversation.h"
#include "cli/console.h"
#include "cli/display.h"
#include "cli/web.h"
#include "output/status_text.h"
#include "logging/log.h"
#include "commands/model_controller.h"
#include "runtime/agent_runtime.h"
#include "slash_commands.h"

#include <stdexcept>
#include <utility>

namespace mint {
using console::print;

Conversation::Conversation(AgentRuntime& runtime, Display& display, ModelService& registry,
                           ModelOptions options, bool show_trace, ProjectSource project,
                           bool semantic_summary, WorkspaceHost host)
    : runtime_(runtime), display_(display), show_trace_(show_trace),
      project_(std::move(project)), semantic_summary_(semantic_summary), host_(std::move(host)),
      models_(std::make_unique<ModelController>(runtime_, registry, std::move(options), host_)) {}

Conversation::~Conversation() = default;

void Conversation::set_reasoning_effort(ReasoningEffort effort) {
    models_->set_initial_effort(effort);
}

void Conversation::set_skills(std::vector<std::string> skills) {
    active_skills_ = std::move(skills);
}

void Conversation::set_agent(std::string name) {
    if (name.empty()) {
        active_agent_.clear();
        return;
    }
    if (host_.extensions.load_agent_profile) {
        const auto profile = host_.extensions.load_agent_profile(name);
        active_agent_ = profile.name;
        return;
    }
    active_agent_ = std::move(name);
}

void Conversation::settings_command(std::string_view verb, std::string_view argument) {
    if (verb == "/permissions" && argument == "reset") {
        if (!host_.permissions.reset_permissions) throw std::runtime_error("Permission reset is unavailable.");
        reset_grants();
        print(stderr, "Session grants cleared. Configured rules unchanged.\n");
    } else if (verb == "/permissions" && !argument.empty()) {
        // Allow toggling edit/shell capabilities and mode only in interactive TTY chat outside plan mode.
        // 仅允许在非规划模式的交互式 TTY 会话中动态切换编辑/命令能力与审批模式。
        const auto [sub, value] = split_command(argument);
        if (sub == "edit" || sub == "shell") {
            if (planning()) throw std::runtime_error("Cannot change permissions during plan research mode.");
            if (value != "on" && value != "off")
                throw std::runtime_error("Use /permissions " + std::string(sub) + " on|off.");
            if (!host_.permissions.set_capability)
                throw std::runtime_error("Runtime permission changes are unavailable in this session.");
            const bool enable = value == "on";
            host_.permissions.set_capability(sub, enable);
            print(stderr, std::string(sub == "edit" ? "File edits " : "Shell commands ") +
                          (enable ? "enabled.\n" : "disabled.\n"));
        } else if (sub == "mode") {
            if (planning()) throw std::runtime_error("Cannot change permissions during plan research mode.");
            if (value != "ask" && value != "auto-edit" && value != "rules" && value != "yolo")
                throw std::runtime_error("Use /permissions mode ask|auto-edit|rules|yolo.");
            if (!host_.permissions.set_permission_mode)
                throw std::runtime_error("Runtime permission changes are unavailable in this session.");
            host_.permissions.set_permission_mode(value);
            print(stderr, "Permission mode set to " + std::string(value) + ".\n");
        } else {
            throw std::runtime_error("Use /permissions, /permissions reset, /permissions edit on|off, "
                                     "/permissions shell on|off or /permissions mode ask|auto-edit|rules|yolo.");
        }
    } else if (!argument.empty()) {
        throw std::runtime_error("Use /permissions, /permissions reset or /config.");
    }
    if (verb == "/config") {
        if (const auto current = models_->current_provider(); !current.empty())
            print(stderr, "Provider  " + current + "\n");
        print(stderr, format_models(runtime_.models().routes()) + host_.permissions.configuration);
        print(stderr, durable_ ? "Durable tasks  enabled (plaintext progress and worker reports)\n"
                               : "Durable tasks  off for new questions\n");
        print(stderr, "Reasoning  " + std::string(reasoning_effort_name(models_->effort())) +
                      "  Summary  " + (semantic_summary_ ? "semantic" : "local") +
                      "  Active skills  " + std::to_string(active_skills_.size()) +
                      (active_agent_.empty() ? "" : "  Active agent  " + active_agent_) + "\n");
    }
    if (planning()) print(stderr, "Plan mode: edits and commands disabled.\n");
    print(stderr, host_.permissions.permission_report ? host_.permissions.permission_report() : "Permission report unavailable.\n");
}

void Conversation::reset_grants() {
    if (host_.permissions.reset_permissions) host_.permissions.reset_permissions();
}

void Conversation::reset_session_views() {
    reset_grants();
    if (draft_.clear()) print(stderr, "Pending attachments cleared.\n");
    traces_.clear();
    display_.reset_tools();
    if (host_.workspace.clear_spills) host_.workspace.clear_spills();
}

void Conversation::open(const std::string& name, bool allow_new, bool quiet) {
    RecoveredUndo undo;
    const bool recovered = runtime_.open(name, allow_new, &undo);
    reset_session_views();
    const auto& state = runtime_.state();
    MINT_LOG_INFO(std::string("[session] opened resumed=") + (state.revision ? "true" : "false") +
                  " turns=" + std::to_string(state.session.history().size() / 2) +
                  " recovered=" + (recovered ? "true" : "false") +
                  " recovered_undo=" + (undo.checkpoint ? "true" : "false"));
    if (quiet) return;
    print(stderr, (state.revision ? "Resumed " : "Started ") + name + "  (" +
          std::to_string(state.session.history().size() / 2) + " turns, local autosave)\n");
    if (undo.checkpoint) {
        const auto id = std::to_string(undo.checkpoint);
        if (undo.hunks) {
            print(stderr, "Recovered interrupted hunk undo of checkpoint #" + id + ". " +
                          (undo.hunks_applied ? "Verified restored hunks: " + std::to_string(undo.hunks)
                                              : "No hunk restoration could be verified") + ".\n");
        } else {
            print(stderr, "Recovered interrupted undo of checkpoint #" + id + ". " +
                          std::to_string(undo.total - undo.remaining) + "/" + std::to_string(undo.total) +
                          " completed, " + std::to_string(undo.remaining) + " remaining.\n");
        }
        if (!undo.remaining) print(stderr, "This undo is complete. Other checkpoints are separate.\n");
        else if (undo.hunks)
            print(stderr, "Review /diff " + id + " and select remaining hunks with /undo " + id +
                          " --hunk N PATH in edit mode.\n");
        else if (undo.selective)
            print(stderr, "Remaining paths may include unselected files. Review /diff " + id +
                          " and select paths again with /undo " + id + " -- PATH ... in edit mode.\n");
        else if (host_.permissions.approve_undo &&
                 (!host_.permissions.capability_enabled || host_.permissions.capability_enabled("edit")))
            print(stderr, "Review /diff " + id + " and confirm /undo " + id + " to continue.\n");
        else print(stderr, "Review /diff " + id + ". Restart with --edit to continue undoing.\n");
    } else if (recovered)
        print(stderr, "Recovered an interrupted turn. Workspace files were left untouched.\n");
    if (runtime_.checkpoints() && !runtime_.checkpoints()->empty())
        print(stderr, "File checkpoints restored. Use /checkpoints or /diff.\n");
    if (host_.permissions.approve_undo &&
        (!host_.permissions.capability_enabled || host_.permissions.capability_enabled("edit")))
        print(stderr, "This session saves file snapshots locally in plain text.\n");
    if (state.session.awaiting_approval())
        print(stderr, "Proposal awaiting review. Use /plan to inspect it or /plan approve to execute.\n");
    if (state.session.paused())
        print(stderr, "Interrupted task available. Use /continue show to inspect it before /continue.\n");
    if (durable_)
        print(stderr, "Durable tasks save prompts, progress and worker reports locally in plaintext.\n");
    show_summary();
    const auto& plan = state.session.plan();
    if (!plan.empty() && !plan.complete()) print(stderr, plan.summary() + "  /plan for details\n");
}

void Conversation::history() const {
    const auto& messages = runtime_.state().session.history();
    if (messages.empty()) print(stderr, "No completed exchanges.\n");
    if (display_.screen().active() && !messages.empty()) {
        std::string text;
        for (const auto& message : messages) text += "[" + message.role + "] " + message.content + "\n";
        if (display_.screen().page("Conversation", text)) return;
    }
    for (const auto& message : messages)
        print(stdout, "[" + message.role + "] " + message.content + "\n");
}

PermissionSnapshot Conversation::permissions() const {
    auto policy = host_.permissions.permission_snapshot ? host_.permissions.permission_snapshot() : PermissionSnapshot{};
    if (!host_.permissions.permission_snapshot) {
        if (host_.permissions.approve_undo) policy.edit = "ask";
        if (host_.workspace.run_shell_command) policy.shell = "ask";
    }
    if (planning()) {
        policy.plan_only = true;
        policy.edit = policy.shell = "off";
        policy.search = false;
    }
    return policy;
}

std::string Conversation::mode_label() const {
    const auto policy = permissions();
    if (policy.plan_only) return "plan · read-only";
    if (policy.edit == "off" && policy.shell == "off") return "read-only";
    auto label = "mode=" + policy.mode + " · edit=" + policy.edit + " shell=" + policy.shell;
    if (policy.shell != "off") label += " sandbox=" + policy.sandbox;
    if (const auto grants = policy.files + policy.commands + policy.jobs)
        label += " · " + std::to_string(grants) + " grants";
    return label;
}

void Conversation::show_status(bool detailed) const {
    const auto& model = runtime_.models();
    const auto& run = runtime_.run_usage();
    const auto& last = runtime_.last_usage();
    const auto window = model.window_policy();
    std::string status = models_->model_label() + " · " + mode_label() + " · " + web_status();
    if (last && last->model == model.primary().model && last->context.occupancy && window.capacity) {
        const auto& context = last->context;
        status += context.initial_input ? " · Context " : " · Context ~";
        status += std::to_string(context.occupancy * 100 / window.capacity) + "%";
    }
    status += " · " + format_cost(run.budget);
    if (run.budget.unconfirmed) status += " incl. holds";
    console::print_styled(stderr, console::Style::Dim, status + "\n");
    if (detailed) {
        const auto& state = runtime_.state();
        print(stderr, "Workspace  " + host_.workspace.root_label + "\nSession  " +
                      (state.name.empty() ? "anonymous" : state.name) +
                      "  turns=" + std::to_string(state.session.history().size() / 2) +
                      "  queued=" + std::to_string(draft_.followups.size()) + "\n");
        if (!state.title.empty()) print(stderr, "Title  " + state.title + "\n");
        if (state.session.paused()) print(stderr, format_task_progress(state));
        if (!state.session.plan().empty()) print(stderr, state.session.plan().summary() + "\n");
        if (last) print(stderr, format_context(last->context) + "\n");
        print(stderr, format_run_usage(run));
    }
}

void Conversation::usage(bool requested) const {
    const auto& last = runtime_.last_usage();
    print(stderr, last ? format_usage(*last, runtime_.max_steps()) : "No questions yet.\n");
    if (requested && host_.permissions.web && last) print(stderr, host_.permissions.web->search_usage());
    const auto& run = runtime_.run_usage();
    if (requested || run.limit_nano_usd) print(stderr, format_run_usage(run));
}

} // namespace mint（命名空间结束）
