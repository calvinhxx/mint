#pragma once

#include <span>
#include <string_view>

namespace mint {

// Completion inserts only the literal name. Help can add argument placeholders.
// 补全只插入命令原文，帮助信息可以额外显示参数占位符。
enum class CommandId {
    Agent, Agents, Attach, Budget, Changes, Checkpoints, Checks, Clear, Commands, Config,
    Connect, Context, Continue, Diff, Disconnect, Doctor, EditPrompt, Exit, Export,
    Fork, Help, History, Init, Instructions, Jobs, Lsp, Mcp,
    Model, Models, Paste, Permissions, Plan, Preview, Providers, Reasoning,
    Recall, Resume, Review, Rewind, Save, Sessions, Skill,
    Skills, Status, Stream, Thinking, Timeline, Trace, Undo,
    Usage, Version, View
};

struct SlashCommand {
    CommandId id;
    std::string_view name;
    std::string_view description;
    std::string_view argument{};
    bool requires_execution = false;
};

std::span<const SlashCommand> slash_commands();
const SlashCommand* find_command(std::string_view command);

struct CommandParts {
    std::string_view verb;
    std::string_view argument;
};

// Split one word at a time. Preserve spaces inside paths, quoted arguments and shell commands.
// 每次只拆分一个词，保留路径、带引号的参数和 Shell 命令内部的空白。
constexpr CommandParts split_command(std::string_view text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == text.npos) return {};
    text = text.substr(first, text.find_last_not_of(" \t") - first + 1);
    const auto split = text.find_first_of(" \t");
    if (split == text.npos) return {text, {}};
    return {text.substr(0, split), text.substr(text.find_first_not_of(" \t", split))};
}

} // namespace mint（命名空间结束）
