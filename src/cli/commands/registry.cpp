#include "slash_commands.h"
#include "build_info.h"

#include <vector>

namespace mint {

std::span<const SlashCommand> slash_commands() {
    static const std::vector<SlashCommand> commands = [] {
        std::vector<SlashCommand> items{
            {CommandId::Help, "/help", "Show help"},
            {CommandId::Init, "/init", "Inspect the repository and draft or update AGENTS.md", "[NOTES]"},
            {CommandId::Commands, "/commands", "List project and user custom slash commands"},
            {CommandId::Permissions, "/permissions", "Show permissions, rule counts and session grants"},
            {CommandId::Permissions, "/permissions reset", "Revoke temporary grants and keep configured rules"},
            {CommandId::Permissions, "/permissions mode", "Set approval mode (ask|auto-edit|rules|yolo)", "MODE", true},
            {CommandId::Config, "/config", "Show effective configuration and sources offline"},
            {CommandId::Model, "/model", "Pick provider, model and reasoning effort (←/→ toggles snapshots)"},
            {CommandId::Model, "/model --keep-chat", "Switch provider while keeping current chat history in memory", "[PROVIDER:MODEL]"},
            {CommandId::Providers, "/providers", "Check available provider settings offline"},
            {CommandId::Connect, "/connect", "Show offline provider setup (never enter a key here)"},
            {CommandId::Disconnect, "/disconnect", "Remove a stored provider key from the system credential store", "PROVIDER keychain"},
            {CommandId::Models, "/models", "Show configured models and rates"},
            {CommandId::Models, "/models list", "List models for the current or named provider"},
            {CommandId::Models, "/models refresh", "Refresh provider models and public metadata"},
            {CommandId::Models, "/models favorites", "Pick a favorite from config.json"},
            {CommandId::Models, "/models recent", "Pick a recently selected model"},
            {CommandId::Models, "/models favorite", "Add the current model to favorites"},
            {CommandId::Models, "/models unfavorite", "Remove the current model from favorites"},
            {CommandId::Models, "/models default", "Use the current provider and model at startup"},
            {CommandId::Save, "/save", "Save chat and checkpoints in plaintext", "NAME"},
            {CommandId::Fork, "/fork", "Copy current chat and checkpoints to a new session", "NAME"},
            {CommandId::Sessions, "/sessions", "List saved sessions for this directory"},
            {CommandId::Sessions, "/sessions rename", "Change this session's display title, keeping its ID", "TITLE"},
            {CommandId::Sessions, "/sessions search", "Search saved sessions by name for this endpoint", "TEXT"},
            {CommandId::Sessions, "/sessions delete", "Delete an inactive saved session", "NAME"},
            {CommandId::Exit, "/exit", "Quit"},
            {CommandId::Export, "/export", "Export chat to a new Markdown file", "PATH", true},
            {CommandId::Resume, "/resume", "Pick or load a session for this endpoint", "[NAME]"},
            {CommandId::Timeline, "/timeline", "Browse exchanges, code snapshots and recovery actions", "[N]"},
            {CommandId::Preview, "/preview", "Preview prompt and file context locally", "[TEXT]"},
            {CommandId::View, "/view", "Show tool output preferences"},
            {CommandId::View, "/view compact", "Fold successful tool calls into a summary"},
            {CommandId::View, "/view full", "Print each tool call"},
            {CommandId::View, "/view tools", "Expand tool details for the last turn"},
            {CommandId::History, "/history", "Show full retained exchanges"},
            {CommandId::Recall, "/recall", "Search previous inputs and edit a draft (Ctrl+R)"},
            {CommandId::Plan, "/plan", "Show current plan and tool counts"},
            {CommandId::Checks, "/checks", "List detected check commands without running them"},
            {CommandId::Plan, "/plan on", "Switch to read-only planning mode"},
            {CommandId::Plan, "/plan approve", "Run the reviewed plan with launch permissions"},
            {CommandId::Plan, "/plan off", "Exit plan mode without running changes"},
            {CommandId::Plan, "/plan clear", "Clear the plan and keep chat history"},
            {CommandId::Continue, "/continue", "Resume paused work with a fresh turn budget"},
            {CommandId::Continue, "/continue show", "Show the paused task and worker progress locally"},
            {CommandId::Continue, "/continue clear", "Drop the paused task without reverting files"},
            {CommandId::Instructions, "/instructions", "Check AGENTS.md chain for the next question"},
            {CommandId::Instructions, "/instructions show", "Preview active rules or a relative path"},
            {CommandId::Instructions, "/instructions scope", "Preload rules for a path (. resets)", "PATH"},
            {CommandId::Instructions, "/instructions off", "Stop attaching AGENTS.md"},
            {CommandId::Instructions, "/instructions on", "Re-enable automatic AGENTS.md loading"},
            {CommandId::Context, "/context", "Show window size, usage, compaction and rules"},
            {CommandId::Context, "/context summary", "Preview stored summary of older turns"},
            {CommandId::Context, "/context compact", "Archive older turns (optional semantic note)"},
            {CommandId::Context, "/context compact preview", "Preview compaction savings offline"},
            {CommandId::Context, "/context mode local", "Use local excerpts only (default)"},
            {CommandId::Context, "/context mode semantic", "Allow one summary call per auto compaction"},
            {CommandId::Context, "/context forget", "Clear stored summary and keep recent history"},
            {CommandId::Context, "/context keep", "Replay up to N recent turns (0-4096)", "N"},
            {CommandId::Context, "/context reset", "Restore automatic history selection"},
            {CommandId::Version, "/version", "Show version and target architecture"},
            {CommandId::Doctor, "/doctor", "Check build, terminal and provider config offline"},
            {CommandId::Doctor, "/doctor network", "Probe main endpoint without an API key"},
            {CommandId::Clear, "/new", "Start an anonymous chat (keeps saved sessions)"},
            {CommandId::Clear, "/clear", "Alias for /new"},
            {CommandId::Status, "/status", "Show workspace, model, mode, context and run cost"},
            {CommandId::Usage, "/usage", "Show last turn usage and cumulative cost"},
            {CommandId::Budget, "/budget", "Show run totals, holds and remaining budget"},
            {CommandId::Trace, "/trace", "Show last or selected turn timeline"},
            {CommandId::Trace, "/trace list", "List the six latest turns in memory"},
            {CommandId::Trace, "/trace clear", "Clear traces and keep chat and usage"},
        };
        if constexpr (build::edit) {
            items.push_back({CommandId::Permissions, "/permissions edit", "Enable or disable file edits (on|off)", "STATE", true});
            items.push_back({CommandId::Changes, "/changes", "Review files changed in this session"});
            items.push_back({CommandId::Changes, "/changes pick", "Choose a file, view its diff and preview undo"});
            items.push_back({CommandId::Changes, "/changes all", "Inspect all files in a checkpoint", "[ID]"});
            items.push_back({CommandId::Changes, "/changes notes", "Show the pending review comments"});
            items.push_back({CommandId::Changes, "/changes clear", "Discard pending review comments"});
            items.push_back({CommandId::Changes, "/changes comment", "Annotate a changed file or hunk"});
            items.push_back({CommandId::Checkpoints, "/checkpoints", "List checkpoints and conflicts blocking undo"});
            items.push_back({CommandId::Diff, "/diff", "Show recorded edits and hunk IDs"});
            items.push_back({CommandId::Undo, "/undo", "Preview undo for a checkpoint (default latest)", {}, true});
        }
        if constexpr (build::shell) {
            items.push_back({CommandId::Permissions, "/permissions shell", "Enable or disable shell commands (on|off)", "STATE", true});
            items.push_back({CommandId::Changes, "/changes git", "Inspect the local Git diff", "[BASE]"});
            items.push_back({CommandId::Review, "/review", "Review local Git changes (optional BASE)"});
            items.push_back({CommandId::Review, "/review preview", "Print bounded Git status and diff offline"});
            items.push_back({CommandId::Jobs, "/jobs", "List background jobs in this session"});
            items.push_back({CommandId::Jobs, "/jobs run", "Start an approved background command (needs --shell)", "CMD", true});
            items.push_back({CommandId::Jobs, "/jobs output", "Show status and output for a job", "ID"});
            items.push_back({CommandId::Jobs, "/jobs stop", "Stop a running job and its process group", "ID"});
        }
        items.push_back({CommandId::Skills, "/skills", "List project and user skills"});
        items.push_back({CommandId::Skill, "/skill", "Manage active skills"});
        items.push_back({CommandId::Skill, "/skill use", "Enable a skill for later questions", "NAME"});
        items.push_back({CommandId::Skill, "/skill drop", "Disable an active skill", "NAME"});
        items.push_back({CommandId::Skill, "/skill clear", "Disable all active skills"});
        items.push_back({CommandId::Agents, "/agents", "List project and user custom agent profiles"});
        items.push_back({CommandId::Agent, "/agent", "Show or manage the active custom agent"});
        items.push_back({CommandId::Agent, "/agent list", "List discovered custom agent profiles"});
        items.push_back({CommandId::Agent, "/agent use", "Activate a custom agent profile", "NAME"});
        items.push_back({CommandId::Agent, "/agent off", "Clear the active custom agent"});
        items.push_back({CommandId::Attach, "/attach", "Queue an image or PDF for the next question", "PATH"});
        items.push_back({CommandId::Attach, "/attach clipboard", "Attach an image from the system clipboard"});
        items.push_back({CommandId::Attach, "/attach list", "List queued attachments"});
        items.push_back({CommandId::Attach, "/attach clear", "Clear queued attachments"});
        items.push_back({CommandId::Paste, "/paste", "Attach an image from the system clipboard"});
        items.push_back({CommandId::EditPrompt, "/edit", "Edit the next prompt in an external editor (Ctrl+G)", "[TEXT]"});
        items.push_back({CommandId::Mcp, "/mcp", "List connected MCP servers and tool counts"});
        items.push_back({CommandId::Lsp, "/lsp", "List connected LSP servers and extensions"});
        items.push_back({CommandId::Stream, "/stream", "Show terminal streaming state"});
        items.push_back({CommandId::Stream, "/stream on", "Enable streaming on terminal stdout"});
        items.push_back({CommandId::Stream, "/stream off", "Disable streaming"});
        items.push_back({CommandId::Reasoning, "/reasoning", "Choose an effort or set a supported level for this model", "[LEVEL]"});
        items.push_back({CommandId::Reasoning, "/reasoning show", "Print the current effort without opening a menu"});
        items.push_back({CommandId::Thinking, "/thinking", "Show or hide reasoning stream (on|off)", "STATE"});
        items.push_back({CommandId::Rewind, "/rewind", "Rewind conversation and plan, keeping files", "[N|pick]"});
        items.push_back({CommandId::Exit, "/quit", "Alias for /exit"});
        return items;
    }();
    return commands;
}

const SlashCommand* find_command(std::string_view command) {
    const auto [verb, argument] = split_command(command);
    const SlashCommand* root = nullptr;
    std::size_t match = 0;
    for (const auto& item : slash_commands()) {
        const auto key = split_command(item.name);
        if (key.verb != verb) continue;
        if (!match && key.argument.empty()) root = &item;
        if (key.argument.size() <= match || !argument.starts_with(key.argument)) continue;
        const auto rest = argument.substr(key.argument.size());
        if (!rest.empty() && rest.front() != ' ' && rest.front() != '\t') continue;
        match = key.argument.size();
        root = &item;
    }
    return root;
}

} // namespace mint（命名空间结束）
