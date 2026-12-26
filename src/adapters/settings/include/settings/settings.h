#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct PermissionRules {
    std::vector<std::string> allow_commands;
    std::vector<std::string> deny_commands;
    std::vector<std::string> allow_edits;
    std::vector<std::string> deny_edits;
};

struct ConfiguredMcpServer {
    std::string name;
    std::vector<std::string> command;
    std::string url;
    std::map<std::string, std::string> headers;
    std::string bearer_token_env;
    std::vector<std::string> allowed_tools;
    std::size_t timeout_seconds = 15;
};

struct ConfiguredLspServer {
    std::string name;
    std::vector<std::string> command;
    std::vector<std::string> extensions;
    std::size_t timeout_seconds = 15;
};

// Structured user (~/.mint/settings.json) and project (.mint/settings.json) settings.
// 结构化用户级（~/.mint/settings.json）与项目级（.mint/settings.json）配置。
struct Settings {
    bool user_loaded = false;
    bool project_loaded = false;
    bool project_skipped_privileged = false;
    std::string verification;
    bool project_verification = false;
    std::vector<std::string> skills;
    PermissionRules permissions;
    std::size_t user_allow_rules = 0;
    std::size_t user_deny_rules = 0;
    std::vector<ConfiguredMcpServer> mcp_servers;
    std::vector<ConfiguredLspServer> lsp_servers;
    std::map<std::string, std::string> hooks;
};

Settings parse_settings(std::string_view text, bool allow_privileged = true);
Settings load_settings(const std::filesystem::path& workspace_root, bool trust_project = false);
bool is_edit_glob_pattern(std::string_view pattern) noexcept;
using EditRuleMatcher = std::function<bool(std::string_view path, bool exact_only)>;
EditRuleMatcher compile_edit_rules_matcher(const std::vector<std::string>& patterns);
enum class CommandSyntax { Posix, PowerShell };
bool command_matches_rule(std::string_view command, std::string_view rule,
                          CommandSyntax syntax = CommandSyntax::Posix) noexcept;
bool command_allowed_by_rule(std::string_view command, std::string_view rule) noexcept;
bool command_allowed_by_rules(std::string_view command, const std::vector<std::string>& allow_rules,
                              bool exact_only = false) noexcept;

} // namespace mint（命名空间结束）
