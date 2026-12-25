#include "cli/conversation.h"
#include "cli/console.h"
#include "cli/display.h"
#include "core/text.h"
#include "runtime/agent_runtime.h"
#include "slash_commands.h"

#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace mint {
using console::print;

void Conversation::rewind_command(std::string_view argument) {
    std::size_t count = 1;
    if (argument == "pick") {
        const auto& messages = runtime_.state().session.history();
        if (messages.empty()) throw std::runtime_error("No conversation history to rewind.");
        std::vector<std::string> choices;
        for (std::size_t i = messages.size(); i; i -= 2) {
            const auto& prompt = messages[i - 2].content;
            choices.push_back("Before #" + std::to_string(i / 2) + "  " +
                              truncate_utf8(clean_output(prompt.substr(0, prompt.find_first_of("\r\n\t"))), 120));
        }
        const auto selected = console::choose_menu("Rewind", choices, 0, "Conversation only. Files stay unchanged.");
        if (!selected) return;
        count = *selected + 1;
    } else if (!argument.empty()) {
        const auto* end = argument.data() + argument.size();
        const auto [ptr, error] = std::from_chars(argument.data(), end, count);
        if (error != std::errc{} || ptr != end || !count)
            throw std::runtime_error("Use /rewind [N].");
    }
    const auto remaining = runtime_.rewind(count);
    print(stderr, "Rewound " + std::to_string(count) + " exchange(s). " +
                  std::to_string(remaining) + " retained. Files on disk are unchanged (use /undo to revert edits).\n");
}

namespace {

std::size_t number(std::string_view text) {
    std::size_t n = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, n);
    if (result.ec != std::errc{} || result.ptr != end || !n)
        throw std::runtime_error("Use /timeline [N] or /timeline fork N NAME.");
    return n;
}

std::string heading(std::string_view prompt) {
    return truncate_utf8(clean_output(prompt.substr(0, prompt.find_first_of("\r\n\t"))), 112);
}

} // namespace（匿名命名空间）

Conversation::CommandEffect Conversation::timeline_command(std::string_view argument) {
    const auto& session = runtime_.state().session;
    const auto& history = session.history();
    const auto count = history.size() / 2;
    const auto* checkpoints = runtime_.checkpoints();
    const auto archive = checkpoints ? checkpoints->archive() : CheckpointArchive{};
    const auto lookup = [&](std::size_t index) {
        return std::ranges::find(archive.turns, session.checkpoint(index), &ArchivedCheckpoint::id);
    };
    if (!count) {
        print(stderr, "No completed exchanges.\n");
        if (!archive.turns.empty()) print(stderr, checkpoints->list());
        return CommandEffect::Next;
    }
    const auto [action, args] = split_command(argument);
    if (action == "fork") {
        const auto [id, name] = split_command(args);
        if (name.empty()) throw std::runtime_error("Use /timeline fork N NAME.");
        const auto n = number(id);
        if (n > count) throw std::runtime_error("Exchange not retained.");
        runtime_.fork_session(std::string(name), count - n);
        reset_session_views();
        print(stderr, "Forked through #" + std::to_string(n) + " to " + std::string(name) +
                      ". Current files and checkpoint stack kept.\n");
        return CommandEffect::ClearHistory;
    }
    std::size_t index = 0;
    if (argument.empty()) {
        std::vector<std::string> rows;
        for (std::size_t n = count; n; --n) {
            auto row = "#" + std::to_string(n) + "  ";
            const auto match = lookup(n - 1);
            if (match != archive.turns.end())
                row += "Edit #" + std::to_string(match->id) + " · " +
                       std::to_string(match->files.size()) + " file(s)  ";
            rows.push_back(row + heading(history[(n - 1) * 2].content));
        }
        const auto pick = console::choose_menu("Timeline", rows, 0, "Newest first · /timeline fork N NAME copies through N");
        if (!pick) return CommandEffect::Next;
        index = count - 1 - *pick;
    } else {
        index = number(argument) - 1;
        if (index >= count) throw std::runtime_error("Exchange not retained.");
    }
    const auto selected = lookup(index);
    const bool linked = selected != archive.turns.end();
    const auto n = std::to_string(index + 1);
    print(stderr, "Exchange #" + n + "  " + heading(history[index * 2].content) +
                  "\nFork here with /timeline fork " + n + " NAME\n");
    enum class Action { Inspect, Diff, Chat, Files, Both, Compact };
    std::vector<std::string> labels;
    std::vector<Action> actions;
    const auto add = [&](Action a, std::string label) {
        labels.push_back(std::move(label));
        actions.push_back(a);
    };
    add(Action::Inspect, "Read question and answer");
    if (linked) add(Action::Diff, "View checkpoint #" + std::to_string(selected->id));
    add(Action::Chat, "Rewind chat before #" + n + " · keep files");
    if (linked && host_.permissions.approve_undo &&
        (!host_.permissions.capability_enabled || host_.permissions.capability_enabled("edit")) && !planning()) {
        add(Action::Files, "Preview undo for this checkpoint · keep chat");
        // Combined recovery only covers an unambiguous latest pair. Older files may overlap.
        // 联合恢复仅处理明确关联的最新一轮，避免旧文件与后续改动重叠。
        if (index + 1 == count && selected->id == archive.turns.back().id)
            add(Action::Both, "Undo this checkpoint and rewind the last exchange");
    }
    if (index + 1 < count) add(Action::Compact, "Summarize locally through #" + n);
    const auto choice = console::choose_menu("Action", labels, 0, "Commands and external side effects cannot be undone.");
    if (!choice) return CommandEffect::Next;
    const auto op = actions.at(*choice);
    switch (op) {
    case Action::Inspect:
        print(stdout, "[user] " + history[index * 2].content + "\n[assistant] " + history[index * 2 + 1].content + "\n");
        break;
    case Action::Diff: display_.diff(checkpoints->diff(selected->id)); break;
    case Action::Chat: rewind_command(std::to_string(count - index)); break;
    case Action::Compact:
        runtime_.archive_through(index + 1);
        print(stderr, "Archived through #" + n + ". Files unchanged.\n");
        break;
    case Action::Files:
    case Action::Both: {
        console::TurnInterrupt guard;
        const auto id = selected->id;
        const auto original = runtime_.state().name;
        print(stderr, runtime_.undo(id, host_.permissions.approve_undo, console::TurnInterrupt::cancelled));
        if (op != Action::Both) break;
        const auto after = checkpoints->archive();
        if (runtime_.state().requires_resume || original != runtime_.state().name ||
            std::ranges::find(after.turns, id, &ArchivedCheckpoint::id) != after.turns.end()) {
            print(stderr, "Chat kept. Undo was incomplete or could not be saved.\n");
            break;
        }
        print(stderr, "File undo complete. Rewinding the conversation separately.\n");
        rewind_command("1");
        break;
    }
    }
    return CommandEffect::Next;
}

} // namespace mint（命名空间结束）
