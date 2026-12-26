#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

inline constexpr std::size_t max_custom_command_bytes = 16 * 1024;
inline constexpr std::size_t max_custom_commands = 32;

// Metadata for a project or user custom slash command defined in commands/<name>.md.
// 项目级或用户级自定义斜杠命令（commands/<name>.md）的元数据。
struct CustomCommandInfo {
    std::string name;
    std::string description;
    std::string argument_hint;
    std::string source; // "project" or "user"（"project" 或 "user"）
    std::size_t bytes = 0;
};

struct CustomCommandDocument {
    CustomCommandInfo info;
    std::string body;
};

bool valid_custom_command_name(std::string_view name) noexcept;
std::vector<CustomCommandInfo> discover_custom_commands(const std::filesystem::path& workspace_root);
std::optional<CustomCommandDocument> try_load_custom_command(const std::filesystem::path& workspace_root,
                                                             std::string_view name);
CustomCommandDocument load_custom_command(const std::filesystem::path& workspace_root, std::string_view name);
std::string expand_custom_command(const CustomCommandDocument& command, std::string_view arguments);

} // namespace mint（命名空间结束）
