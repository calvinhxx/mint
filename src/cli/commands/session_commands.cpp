#include "cli/conversation.h"
#include "cli/console.h"
#include "cli/display.h"
#include "checkpoint_args.h"
#include "slash_commands.h"
#include "runtime/agent_runtime.h"
#include "core/text.h"

#include <algorithm>

#include <stdexcept>
#include <utility>

namespace mint {
using console::print;

void Conversation::changes_command(std::string_view argument) {
    const auto [mode, base] = split_command(argument);
    if (mode == "git") {
        review_command(std::string("preview") + (base.empty() ? "" : " " + std::string(base)), false);
        return;
    }
    if (mode == "notes" || mode == "clear") {
        if (!base.empty()) throw std::runtime_error("Use /changes notes or /changes clear.");
        if (mode == "clear") draft_.feedback.clear();
        print(stderr, draft_.feedback.empty() ? "No pending review notes.\n" : draft_.feedback);
        return;
    }
    const auto* history = runtime_.checkpoints();
    if (!history || history->empty()) {
        print(stderr, "No checkpoints. Use /changes git for local Git changes.\n");
        return;
    }
    if (mode.empty()) {
        print(stderr, history->list() + "Use /changes pick to inspect a file or /changes git [BASE] for Git.\n");
        return;
    }
    if (mode == "all") {
        if (!base.empty()) {
            checkpoint_command("/diff", base);
            return;
        }
        const auto stack = history->archive();
        std::string report;
        for (auto it = stack.turns.rbegin(); it != stack.turns.rend(); ++it)
            report += "Checkpoint #" + std::to_string(it->id) + "\n" + history->diff(it->id) + "\n";
        display_.diff(report);
        return;
    }
    if ((mode != "pick" && mode != "comment") || !base.empty())
        throw std::runtime_error("Use /changes pick, all [ID], comment, notes, clear or git [BASE].");
    const auto archive = history->archive();
    std::vector<std::pair<std::size_t, std::size_t>> files;
    std::vector<std::string> rows;
    for (std::size_t i = archive.turns.size(); i; --i) {
        const auto& turn = archive.turns[i - 1];
        for (std::size_t j = 0; j < turn.files.size(); ++j) {
            const auto& file = turn.files[j];
            files.emplace_back(i - 1, j);
            rows.push_back("#" + std::to_string(turn.id) + (file.created ? "  A  " : "  M  ") + file.path);
        }
    }
    const auto selected = console::choose_menu("Changes", rows, 0, "Select a file to review");
    if (!selected) return;
    const auto [index, slot] = files.at(*selected);
    const auto& turn = archive.turns[index];
    const auto& file = turn.files[slot];
    display_.diff(history->diff(turn.id, {file.path}));
    if (mode == "comment") {
        auto reference = "Checkpoint #" + std::to_string(turn.id) + " · " + file.path;
        const auto ids = file.remaining_hunks();
        if (!ids.empty()) {
            std::vector<std::string> targets{"Whole file"};
            for (auto id : ids) targets.push_back("Hunk " + std::to_string(id));
            const auto scope = console::choose_menu("Comment", targets);
            if (!scope) return;
            if (*scope) reference += " · " + targets[*scope];
        }
        print(stderr, "Feedback> ");
        std::string note;
        if (!console::read_input(note) || note.find_first_not_of(" \t") == note.npos) return;
        if (!is_text(note) || unsafe_display(note) || draft_.feedback.size() + reference.size() + note.size() > 8192)
            throw std::runtime_error("Use plain text and keep the review notes within 8 KiB.");
        draft_.feedback += reference + "\n" + note + "\n";
        print(stderr, "Added to your next question. /changes notes to review or /changes clear to discard.\n");
        return;
    }
    if (!host_.permissions.approve_undo || planning()) return;
    if (host_.permissions.capability_enabled && !host_.permissions.capability_enabled("edit")) return;
    const auto target = archive.undo_target(archive.turns.size() - 1 - index);
    if (target.actions.at(slot) == UndoTarget::Action::Blocked) {
        print(stderr, "A later checkpoint touches this path. Review it first.\n");
        return;
    }
    const auto hunks = file.remaining_hunks();
    std::vector<std::string> choices{"Keep changes", "Preview undo for this file"};
    for (const auto hunk : hunks)
        choices.push_back("Preview undo for hunk " + std::to_string(hunk));
    const auto action = console::choose_menu("Review", choices);
    if (!action || !*action) return;
    UndoOptions options;
    options.paths.push_back(file.path);
    if (*action >= 2) options.hunks.emplace(1, hunks.at(*action - 2));
    console::TurnInterrupt guard;
    print(stderr, runtime_.undo(turn.id, host_.permissions.approve_undo, console::TurnInterrupt::cancelled, options));
}

void Conversation::checkpoint_command(std::string_view verb, std::string_view argument) {
    const auto* checkpoints = runtime_.checkpoints();
    if (!checkpoints || checkpoints->empty()) {
        print(stderr, "No checkpoints.\n");
        return;
    }
    console::TurnInterrupt guard;
    if (verb == "/checkpoints") {
        if (!argument.empty()) throw std::runtime_error("Use /checkpoints without arguments.");
        print(stderr, checkpoints->list());
        return;
    }
    auto args = parse_checkpoint_args(argument, verb == "/undo");
    if (verb == "/diff") display_.diff(checkpoints->diff(args.id, args.paths));
    else if (!host_.permissions.approve_undo ||
             (host_.permissions.capability_enabled && !host_.permissions.capability_enabled("edit")))
        print(stderr, "Read-only file access. Restart with --edit or run /permissions edit on to use /undo.\n");
    else {
        print(stderr, runtime_.undo(args.id, host_.permissions.approve_undo, console::TurnInterrupt::cancelled,
                                   {std::move(args.paths), args.skip_conflicts, std::move(args.hunks)}));
    }
}

std::vector<std::pair<std::string, std::string>> Conversation::recent_entries() const {
    const auto endpoint = runtime_.models().session_scope();
    if (host_.sessions.recent_entries) return host_.sessions.recent_entries(endpoint);
    if (!host_.sessions.recent_sessions) throw std::runtime_error("Session listing is unavailable.");
    std::vector<std::pair<std::string, std::string>> entries;
    for (const auto& id : host_.sessions.recent_sessions(endpoint)) entries.emplace_back(id, "");
    return entries;
}

Conversation::CommandEffect Conversation::resume_command(std::string_view name) {
    if (name.empty()) {
        const auto sessions = recent_entries();
        if (sessions.empty()) throw std::runtime_error("No saved sessions for this workspace and endpoint.");
        std::vector<std::string> labels;
        for (const auto& [id, title] : sessions) labels.push_back(title.empty() ? id : id + "  " + title);
        const auto selected = console::choose_menu("Session", labels, 0, "Most recent first");
        if (!selected) return CommandEffect::Next;
        open(sessions.at(*selected).first, false);
    } else open(std::string(name), false);
    return CommandEffect::ClearHistory;
}

void Conversation::session_command(std::string_view verb, std::string_view argument) {
    if (verb == "/sessions") {
        if (argument.empty()) {
            if (!host_.sessions.list_sessions) throw std::runtime_error("Session listing is unavailable.");
            print(stderr, host_.sessions.list_sessions());
            return;
        }
        const auto [action, value] = split_command(argument);
        if (action == "rename" && !value.empty()) {
            runtime_.set_session_title(std::string(value));
            print(stderr, "Session title  " + runtime_.state().title + "  ·  ID " + runtime_.state().name + "\n");
            return;
        }
        if (action == "search" && !value.empty()) {
            bool found = false;
            for (const auto& [name, title] : recent_entries()) {
                if (name.find(value) == name.npos && title.find(value) == title.npos) continue;
                print(stderr, name + (title.empty() ? "" : "  " + title) + "\n");
                found = true;
            }
            if (!found) print(stderr, "No matching recent sessions.\n");
            return;
        }
        if (action != "delete" || value.empty()) throw std::runtime_error("Use /sessions, /sessions rename TITLE, /sessions search TEXT or /sessions delete NAME.");
        const std::string name(value);
        print(stderr, runtime_.remove_session(name) ? "Deleted session " + name + ".\n"
                                                    : "Session not found: " + name + "\n");
    } else if (verb == "/export") {
        if (argument.empty()) throw std::runtime_error("Specify an export file path.");
        if (!host_.workspace.export_markdown) throw std::runtime_error("Export is unavailable.");
        console::TurnInterrupt guard;
        const auto md = format_markdown(runtime_.state(), runtime_.models().primary().model);
        const std::string path(argument);
        host_.workspace.export_markdown(path, md, console::TurnInterrupt::cancelled);
        print(stderr, "Exported conversation to " + path + ".\n");
    } else if (verb == "/fork") {
        if (argument.empty()) throw std::runtime_error("Specify a new session name.");
        runtime_.fork_session(std::string(argument));
        reset_session_views();
        print(stderr, "Forked to " + runtime_.state().name + " (from " +
                      runtime_.state().forked_from + "). Local autosave on.\n");
        if (runtime_.state().has_checkpoints())
            print(stderr, "File checkpoints copied locally in plain text.\n");
    } else if (verb == "/save") {
        if (argument.empty()) throw std::runtime_error("Specify a session name.");
        const std::string name(argument);
        runtime_.save(name);
        print(stderr, "Saved " + name + ". Local autosave on.\n");
        if (runtime_.state().has_checkpoints())
            print(stderr, "File checkpoints saved locally in plain text.\n");
    }
}

} // namespace mint（命名空间结束）
