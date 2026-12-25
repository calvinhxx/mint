#include "cli/conversation.h"
#include "cli/console.h"
#include "slash_commands.h"

#include <algorithm>
#include <stdexcept>

namespace mint {
using console::print;

void Conversation::skill_command(std::string_view argument) {
    if (argument.empty()) {
        print(stderr, "Use /skill use NAME, /skill drop NAME or /skill clear.\n");
        return;
    }
    const auto [action, name] = split_command(argument);
    if (action == "clear" && name.empty()) {
        active_skills_.clear();
        print(stderr, "Cleared active skills.\n");
        return;
    }
    if ((action != "use" && action != "drop") || name.empty() || name.find_first_of(" \t") != name.npos)
        throw std::runtime_error("Use /skill use NAME, /skill drop NAME or /skill clear.");
    const auto found = std::ranges::find(active_skills_, name);
    if (action == "drop") {
        if (found == active_skills_.end()) print(stderr, "Skill not active: " + std::string(name) + "\n");
        else {
            active_skills_.erase(found);
            print(stderr, "Deactivated skill " + std::string(name) + ".\n");
        }
    } else if (found != active_skills_.end()) {
        print(stderr, "Skill already active: " + std::string(name) + "\n");
    } else {
        if (active_skills_.size() >= 4) throw std::runtime_error("At most 4 skills can be active at once.");
        if (host_.extensions.validate_skill) host_.extensions.validate_skill(name);
        active_skills_.emplace_back(name);
        print(stderr, "Activated skill " + std::string(name) + ".\n");
    }
}

void Conversation::agent_command(std::string_view argument) {
    if (argument.empty() || argument == "list") {
        if (argument.empty() && !active_agent_.empty())
            print(stderr, "Active agent  " + active_agent_ + "\n");
        print(stderr, host_.extensions.list_agents ? host_.extensions.list_agents(active_agent_)
                                                   : "No custom agents discovered.\n");
        return;
    }
    if (argument == "off" || argument == "clear") {
        active_agent_.clear();
        print(stderr, "Cleared active agent.\n");
        return;
    }
    const auto [action, value] = split_command(argument);
    const std::string_view name = (action == "use") ? value : argument;
    if (name.empty() || name.find_first_of(" \t") != name.npos)
        throw std::runtime_error("Use /agent, /agent list, /agent use NAME or /agent off.");
    if (!host_.extensions.load_agent_profile)
        throw std::runtime_error("Custom agents are unavailable.");
    const auto profile = host_.extensions.load_agent_profile(name);
    active_agent_ = profile.name;
    print(stderr, "Active agent set to " + active_agent_ + ".\n");
}

void Conversation::paste_command() {
    if (durable_) throw std::runtime_error("Durable tasks cannot restore attachments. Use a separate chat.");
    if (!host_.workspace.load_clipboard_attachment)
        throw std::runtime_error("Clipboard attachments are unavailable.");
    if (draft_.attachments.size() >= 4) throw std::runtime_error("At most 4 attachments can be queued.");
    auto att = host_.workspace.load_clipboard_attachment();
    const auto desc = att.filename + " (" + att.mime_type + ", " + std::to_string(att.raw_bytes) + " bytes)";
    draft_.attachments.push_back(std::move(att));
    print(stderr, "Attached " + desc + " for the next question.\n");
}

void Conversation::edit_prompt_command(std::string_view initial) {
    if (!host_.workspace.edit_in_external_editor)
        throw std::runtime_error("External editor is unavailable.");
    auto updated = host_.workspace.edit_in_external_editor(initial);
    if (!updated || updated->find_first_not_of(" \t\r\n") == std::string::npos) {
        print(stderr, "Prompt editor cancelled or empty.\n");
        return;
    }
    ask(std::move(*updated), console::is_terminal(stdout));
}

void Conversation::attach_command(std::string_view argument) {
    if (argument == "clipboard") {
        paste_command();
        return;
    }
    if (argument.empty() || argument == "list") {
        if (draft_.attachments.empty()) {
            print(stderr, "No queued attachments.\n");
            return;
        }
        for (std::size_t i = 0; i < draft_.attachments.size(); ++i) {
            const auto& att = draft_.attachments[i];
            print(stderr, std::to_string(i + 1) + ". " + att.filename + " (" +
                          att.mime_type + ", " + std::to_string(att.raw_bytes) + " bytes)\n");
        }
        return;
    }
    if (argument == "clear") {
        draft_.attachments.clear();
        print(stderr, "Cleared queued attachments.\n");
        return;
    }
    if (durable_) throw std::runtime_error("Durable tasks cannot restore attachments. Use a separate chat.");
    if (!host_.workspace.load_attachment) throw std::runtime_error("Attachments are unavailable.");
    if (draft_.attachments.size() >= 4) throw std::runtime_error("At most 4 attachments can be queued.");
    auto att = host_.workspace.load_attachment(argument);
    const auto desc = att.filename + " (" + att.mime_type + ", " + std::to_string(att.raw_bytes) + " bytes)";
    draft_.attachments.push_back(std::move(att));
    print(stderr, "Attached " + desc + " for the next question.\n");
}

void Conversation::jobs_command(std::string_view argument) const {
    const auto [action, value] = split_command(argument);
    constexpr auto unavailable = "Background jobs are unavailable in this build.\n";
    const bool single_id = !value.empty() && value.find_first_of(" \t") == value.npos;
    if (!host_.workspace.list_jobs) print(stderr, unavailable);
    else if (action.empty()) print(stderr, host_.workspace.list_jobs());
    else if (action == "run" && !value.empty()) {
        const bool shell_on = !host_.permissions.capability_enabled || host_.permissions.capability_enabled("shell");
        if (!host_.workspace.start_job || !shell_on) {
            print(stderr, "Shell commands disabled. Restart with --shell or run /permissions shell on to use /jobs run.\n");
            return;
        }
        console::TurnInterrupt guard;
        const auto id = host_.workspace.start_job(std::string(value), console::TurnInterrupt::cancelled);
        print(stderr, "Started background job " + id + ".\n");
    } else if (action == "output" && single_id) {
        if (host_.workspace.read_job) print(stdout, host_.workspace.read_job(value));
        else print(stderr, unavailable);
    } else if (action == "stop" && single_id) {
        print(stderr, host_.workspace.stop_job ? host_.workspace.stop_job(value) : unavailable);
    } else throw std::runtime_error("Use /jobs, /jobs run CMD, /jobs output ID or /jobs stop ID.");
}

} // namespace mint（命名空间结束）
