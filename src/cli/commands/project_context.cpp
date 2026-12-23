#include "cli/conversation.h"
#include "cli/console.h"
#include "slash_commands.h"

#include <stdexcept>

namespace mint {

std::string ProjectSource::describe(bool preview, std::string_view path) const {
    if (!start || (!enabled && !preview)) return "AGENTS.md  disabled\n";
    if (path.empty()) path = scope;
    const auto chain = start()(path, false);
    auto status = "Scope  " + std::string(path) + (enabled ? "\n" : "  disabled\n");
    if (chain.empty()) return status + "AGENTS.md  not found along this path\n";
    for (const auto& rule : chain) {
        status += rule.path + "  ";
        if (rule.text.empty()) {
            status += "empty\n";
            continue;
        }
        status += std::to_string(rule.text.size()) + " bytes\n";
        if (preview) {
            status += "--- " + rule.path + " ---\n" + rule.text;
            if (!status.ends_with('\n')) status += '\n';
            status += "--- End of " + rule.path + " ---\n";
        }
    }
    if (chain.size() > 1) status += "Deeper rules take precedence within their own directories.\n";
    return status;
}

void Conversation::instructions_command(std::string_view argument) {
    const auto [verb, path] = split_command(argument);
    if (verb == "show") {
        console::print(stderr, project_.describe(true, path));
        return;
    }
    if (verb == "scope" && !path.empty()) {
        if (!project_.enabled) throw std::invalid_argument("Use /instructions on before setting a scope.");
        const auto status = project_.describe(false, path);
        project_.scope = path;
        console::print(stderr, status);
        return;
    }
    if (argument == "off") project_.enabled = false;
    else if (argument == "on") project_.enabled = true;
    else if (!argument.empty())
        throw std::invalid_argument("Use /instructions [show [PATH] | scope PATH | on | off].");
    console::print(stderr, project_.describe());
}

} // namespace mint（命名空间结束）
