#include "settings/settings.h"
#include "config_io.h"
#include "core/glob.h"
#include "core/project_path.h"
#include "core/text.h"
#include "platform/paths.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr std::size_t max_settings_bytes = 128 * 1024;
constexpr std::size_t max_settings_depth = 6;
constexpr std::size_t max_configured_skills = 4;
constexpr std::size_t max_rule_bytes = 256;
constexpr std::size_t max_mcp_headers = 16;

std::string lower_ascii(std::string_view input) {
    std::string out(input);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return out;
}

bool valid_env_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128) return false;
    const auto is_alpha = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); };
    if (!is_alpha(name.front()) && name.front() != '_') return false;
    for (const char ch : name) {
        if (!is_alpha(ch) && !(ch >= '0' && ch <= '9') && ch != '_') return false;
    }
    return true;
}

bool valid_hook_event(std::string_view event) noexcept {
    // Supported lifecycle hook events including stop.
    // 支持的生命周期钩子事件（包含 stop）。
    return event == "pre_turn" || event == "post_turn" || event == "pre_tool" || event == "post_tool" ||
           event == "stop";
}

bool is_sensitive_glob_segment(std::string_view segment) noexcept {
    return segment == "." || segment == ".." || segment == ".env" || segment.starts_with(".env.") ||
           segment == ".git" || segment == ".mint";
}

void validate_edit_rule(const std::string& pattern, const std::string& perm_key, bool is_deny) {
    const bool is_glob = is_edit_glob_pattern(pattern);
    if (!is_glob && !is_deny) {
        if (!project_path::valid_components(pattern) || pattern.find_first_of("\\\t") != pattern.npos)
            throw std::runtime_error("Expected a workspace-relative file path or glob for permissions." + perm_key);
        return;
    }
    // Reject empty, absolute, backslash, control-char, and parent-segment rules.
    // Exempt deny_edits from dotfile/.env/.git/.mint rejections for defense-in-depth rules.
    // 拒绝空串、绝对路径、反斜杠、控制字符与父目录跳转；deny_edits 允许显式屏蔽 .env/.git/.mint 等敏感文件。
    if (pattern.empty() || pattern.starts_with('/') || pattern.find('\\') != pattern.npos ||
        pattern.find('\t') != pattern.npos || pattern.find("//") != pattern.npos ||
        unsafe_display(pattern)) {
        throw std::runtime_error(is_glob ? ("Invalid glob pattern for permissions." + perm_key)
                                         : ("Expected a workspace-relative file path or glob for permissions." + perm_key));
    }
    std::size_t pos = 0;
    while (pos <= pattern.size()) {
        const auto sep = pattern.find_first_of(is_glob ? "/{,}" : "/", pos);
        const auto token = pattern.substr(pos, sep == pattern.npos ? pattern.size() - pos : sep - pos);
        const bool bad = is_deny ? (token == "." || token == "..") : is_sensitive_glob_segment(token);
        if (bad)
            throw std::runtime_error("Disallowed path segment in glob pattern for permissions." + perm_key);
        if (sep == pattern.npos) break;
        pos = sep + 1;
    }
    if (is_glob) static_cast<void>(compile_glob(pattern));
}

std::string require_line(const std::string& label, const Json& value, std::size_t max_bytes = 1024) {
    if (!value.is_string()) throw std::runtime_error("Expected string for settings.json " + label + ".");
    auto text = value.get<std::string>();
    if (text.empty() || text.size() > max_bytes || !is_text(text) ||
        text.find_first_of("\r\n") != text.npos || unsafe_display(text)) {
        throw std::runtime_error("Invalid string for settings.json " + label + ".");
    }
    return text;
}

std::vector<std::string> require_string_array(const std::string& label, const Json& value, bool nonempty,
                                              std::size_t max_bytes = 1024) {
    if (!value.is_array()) throw std::runtime_error("Expected array for settings.json " + label + ".");
    if (nonempty && value.empty())
        throw std::runtime_error("Expected non-empty array for settings.json " + label + ".");
    std::vector<std::string> items;
    items.reserve(value.size());
    for (const auto& entry : value) items.push_back(require_line(label, entry, max_bytes));
    return items;
}

std::size_t require_timeout(const std::string& label, const Json& value) {
    if (!value.is_number_unsigned())
        throw std::runtime_error("Expected integer timeout_seconds for settings.json " + label + ".");
    const auto seconds = value.get<std::uint64_t>();
    if (seconds < 1 || seconds > 60)
        throw std::runtime_error("Expected timeout_seconds in 1..60 for settings.json " + label + ".");
    return static_cast<std::size_t>(seconds);
}

std::string normalize_extension(std::string ext) {
    if (ext.size() < 2 || ext.front() != '.' || ext.find_first_of("/\\ \t") != ext.npos)
        throw std::runtime_error("Invalid LSP file extension in settings.json: " + ext);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return ext;
}

void append_unique(std::vector<std::string>& target, const std::vector<std::string>& source) {
    for (const auto& item : source) {
        if (std::ranges::find(target, item) == target.end()) target.push_back(item);
    }
}

} // namespace（匿名命名空间）

bool is_edit_glob_pattern(std::string_view pattern) noexcept {
    return pattern.find_first_of("*?[]{}") != pattern.npos;
}

Settings parse_settings(std::string_view text, bool allow_privileged) {
    if (text.size() > max_settings_bytes)
        throw std::runtime_error("settings.json exceeds 128 KiB.");
    const auto normalized = strip_jsonc(text);
    // Bound JSON nesting before building the DOM.
    // 在构建 DOM 之前限制 JSON 嵌套深度。
    const auto bounded = [](int depth, Json::parse_event_t, Json&) {
        if (depth > static_cast<int>(max_settings_depth))
            throw std::runtime_error("settings.json exceeds maximum nesting depth.");
        return true;
    };
    const auto data = Json::parse(normalized.begin(), normalized.end(), bounded, false);
    if (data.is_discarded() || !data.is_object())
        throw std::runtime_error("Invalid JSON in settings.json. Expected a JSON object.");

    Settings out;
    for (const auto& [key, value] : data.items()) {
        if (key == "skills") {
            const auto skills = require_string_array("skills", value, false, 48);
            if (skills.size() > max_configured_skills)
                throw std::runtime_error("settings.json supports at most 4 skills.");
            std::set<std::string> seen;
            for (const auto& name : skills) {
                if (!valid_identifier(name))
                    throw std::runtime_error("Invalid skill name in settings.json: " + name);
                if (!seen.insert(name).second)
                    throw std::runtime_error("Duplicate skill name in settings.json: " + name);
                out.skills.push_back(name);
            }
        } else if (key == "verification") {
            const auto id = require_line("verification", value, 128);
            if (id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-/") != id.npos)
                throw std::runtime_error("Expected a verification ID from mint --checks.");
            if (allow_privileged) out.verification = id;
            else out.project_skipped_privileged = true;
        } else if (key == "permissions") {
            if (!value.is_object())
                throw std::runtime_error("Expected object for settings.json permissions.");
            for (const auto& [perm_key, perm_val] : value.items()) {
                if (perm_key == "deny_commands") {
                    out.permissions.deny_commands =
                        require_string_array("permissions.deny_commands", perm_val, false, max_rule_bytes);
                } else if (perm_key == "allow_commands") {
                    auto rules = require_string_array("permissions.allow_commands", perm_val, false, max_rule_bytes);
                    if (allow_privileged) out.permissions.allow_commands = std::move(rules);
                    else if (!rules.empty()) out.project_skipped_privileged = true;
                } else if (perm_key == "allow_edits" || perm_key == "deny_edits") {
                    auto paths = require_string_array("permissions." + perm_key, perm_val, false);
                    const bool is_deny = perm_key == "deny_edits";
                    for (const auto& path : paths) validate_edit_rule(path, perm_key, is_deny);
                    if (is_deny) out.permissions.deny_edits = std::move(paths);
                    else if (allow_privileged) out.permissions.allow_edits = std::move(paths);
                    else if (!paths.empty()) out.project_skipped_privileged = true;
                } else {
                    throw std::runtime_error("Unknown key in settings.json permissions: " + perm_key);
                }
            }
        } else if (key == "mcp_servers") {
            if (!value.is_object())
                throw std::runtime_error("Expected object for settings.json mcp_servers.");
            for (const auto& [name, entry] : value.items()) {
                if (!valid_identifier(name))
                    throw std::runtime_error("Invalid MCP server name in settings.json: " + name);
                if (!entry.is_object())
                    throw std::runtime_error("Expected object for settings.json mcp_servers." + name + ".");
                ConfiguredMcpServer server;
                server.name = name;
                for (const auto& [field, fval] : entry.items()) {
                    const auto label = "mcp_servers." + name + "." + field;
                    if (field == "command") server.command = require_string_array(label, fval, true);
                    else if (field == "url") server.url = require_line(label, fval);
                    else if (field == "headers") {
                        if (!fval.is_object())
                            throw std::runtime_error("Expected object for settings.json " + label + ".");
                        if (fval.size() > max_mcp_headers)
                            throw std::runtime_error("settings.json " + label + " supports at most 16 headers.");
                        for (const auto& [hname, hval] : fval.items()) {
                            if (!valid_header_name(hname))
                                throw std::runtime_error("Invalid header name in settings.json " + label + ".");
                            const auto lower = lower_ascii(hname);
                            if (lower == "authorization")
                                throw std::runtime_error("Use bearer_token_env instead of a literal Authorization header in settings.json.");
                            if (is_reserved_http_header(lower))
                                throw std::runtime_error("Header overrides a reserved transport header in settings.json " + label + ".");
                            server.headers[hname] = require_line(label + "." + hname, hval, 1024);
                        }
                    } else if (field == "bearer_token_env") {
                        auto env_name = require_line(label, fval, 128);
                        if (!valid_env_name(env_name))
                            throw std::runtime_error("Invalid environment variable name in settings.json " + label + ".");
                        server.bearer_token_env = std::move(env_name);
                    } else if (field == "allowed_tools") {
                        server.allowed_tools = require_string_array(label, fval, true, 48);
                        // Allow wildcard "*" only as the sole entry in allowed_tools.
                        // 仅当 "*" 作为 allowed_tools 唯一元素时允许通配注册。
                        if (std::ranges::find(server.allowed_tools, "*") != server.allowed_tools.end()) {
                            if (server.allowed_tools.size() != 1)
                                throw std::runtime_error("Wildcard '*' in settings.json " + label + " must be the only element.");
                        } else {
                            std::set<std::string> seen;
                            for (const auto& tool : server.allowed_tools) {
                                if (!valid_identifier(tool) || !seen.insert(tool).second)
                                    throw std::runtime_error("Invalid or duplicate tool in settings.json " + label + ".");
                            }
                        }
                    } else if (field == "timeout_seconds") {
                        server.timeout_seconds = require_timeout(label, fval);
                    } else {
                        throw std::runtime_error("Unknown key in settings.json " + label + ".");
                    }
                }
                if ((server.command.empty() == server.url.empty()) || server.allowed_tools.empty())
                    throw std::runtime_error("settings.json mcp_servers." + name +
                                             " requires allowed_tools and exactly one of command or url.");
                if ((!server.headers.empty() || !server.bearer_token_env.empty()) && server.url.empty())
                    throw std::runtime_error("settings.json mcp_servers." + name +
                                             " headers and bearer_token_env require url.");
                if (allow_privileged) out.mcp_servers.push_back(std::move(server));
                else out.project_skipped_privileged = true;
            }
        } else if (key == "lsp_servers") {
            if (!value.is_object())
                throw std::runtime_error("Expected object for settings.json lsp_servers.");
            for (const auto& [name, entry] : value.items()) {
                if (!valid_identifier(name))
                    throw std::runtime_error("Invalid LSP server name in settings.json: " + name);
                if (!entry.is_object())
                    throw std::runtime_error("Expected object for settings.json lsp_servers." + name + ".");
                ConfiguredLspServer server;
                server.name = name;
                for (const auto& [field, fval] : entry.items()) {
                    const auto label = "lsp_servers." + name + "." + field;
                    if (field == "command") server.command = require_string_array(label, fval, true);
                    else if (field == "extensions") {
                        for (auto ext : require_string_array(label, fval, false, 32))
                            server.extensions.push_back(normalize_extension(std::move(ext)));
                    } else if (field == "timeout_seconds") {
                        server.timeout_seconds = require_timeout(label, fval);
                    } else {
                        throw std::runtime_error("Unknown key in settings.json " + label + ".");
                    }
                }
                if (server.command.empty())
                    throw std::runtime_error("settings.json lsp_servers." + name + " requires command.");
                if (allow_privileged) out.lsp_servers.push_back(std::move(server));
                else out.project_skipped_privileged = true;
            }
        } else if (key == "hooks") {
            if (!value.is_object())
                throw std::runtime_error("Expected object for settings.json hooks.");
            for (const auto& [event, cmd] : value.items()) {
                if (!valid_hook_event(event))
                    throw std::runtime_error("Unknown hook event in settings.json: " + event);
                auto command = require_line("hooks." + event, cmd);
                if (allow_privileged) out.hooks[event] = std::move(command);
                else out.project_skipped_privileged = true;
            }
        } else {
            throw std::runtime_error("Unknown key in settings.json: " + key);
        }
    }
    return out;
}

Settings load_settings(const fs::path& workspace_root, bool trust_project) {
    Settings merged;
    std::optional<fs::path> user_home;
    if (const auto home = platform::mint_home()) {
        user_home = *home;
        if (const auto user_text = settings_detail::read_regular_config_file(*home / "settings.json", max_settings_bytes, "settings.json")) {
            auto user = parse_settings(*user_text, true);
            merged = std::move(user);
            merged.user_loaded = true;
            merged.user_allow_rules = merged.permissions.allow_commands.size() + merged.permissions.allow_edits.size();
            merged.user_deny_rules = merged.permissions.deny_commands.size() + merged.permissions.deny_edits.size();
        }
    }

    const auto dot_mint = workspace_root / ".mint";
    std::error_code ec;
    const auto dot_status = fs::symlink_status(dot_mint, ec);
    if (!ec && fs::exists(dot_status)) {
        if (fs::is_symlink(dot_status))
            throw std::runtime_error("Project .mint directory must not be a symlink.");
        // Skip the project pass when the workspace is $HOME itself so user settings are not double-loaded.
        // 当工作区本身就是 $HOME 时跳过项目级读取，避免将用户配置重复合并。
        if (user_home) {
            std::error_code eq_ec;
            const auto user_canon = fs::weakly_canonical(*user_home, eq_ec);
            const auto dot_canon = fs::weakly_canonical(dot_mint, eq_ec);
            if (!eq_ec && user_canon == dot_canon) return merged;
        }
        if (const auto project_text = settings_detail::read_regular_config_file(dot_mint / "settings.json", max_settings_bytes, "settings.json")) {
            // Skip privileged project entries unless the user explicitly trusts this workspace.
            // 未显式信任项目时跳过其中的特权配置项（外部服务、钩子与自动放行规则）。
            auto project = parse_settings(*project_text, trust_project);
            merged.project_loaded = true;
            merged.project_skipped_privileged = project.project_skipped_privileged;
            if (!project.verification.empty()) {
                merged.verification = std::move(project.verification);
                merged.project_verification = true;
            }

            std::vector<std::string> skills;
            append_unique(skills, project.skills);
            append_unique(skills, merged.skills);
            if (skills.size() > max_configured_skills) skills.resize(max_configured_skills);
            merged.skills = std::move(skills);

            append_unique(merged.permissions.deny_commands, project.permissions.deny_commands);
            append_unique(merged.permissions.allow_commands, project.permissions.allow_commands);
            append_unique(merged.permissions.deny_edits, project.permissions.deny_edits);
            append_unique(merged.permissions.allow_edits, project.permissions.allow_edits);

            for (auto& server : project.mcp_servers) {
                const auto it = std::ranges::find(merged.mcp_servers, server.name, &ConfiguredMcpServer::name);
                if (it != merged.mcp_servers.end()) *it = std::move(server);
                else merged.mcp_servers.push_back(std::move(server));
            }
            for (auto& server : project.lsp_servers) {
                const auto it = std::ranges::find(merged.lsp_servers, server.name, &ConfiguredLspServer::name);
                if (it != merged.lsp_servers.end()) *it = std::move(server);
                else merged.lsp_servers.push_back(std::move(server));
            }
            for (auto& [event, cmd] : project.hooks) {
                merged.hooks[event] = std::move(cmd);
            }
        }
    }
    return merged;
}

EditRuleMatcher compile_edit_rules_matcher(const std::vector<std::string>& patterns) {
    struct Entry {
        std::string raw;
        bool is_glob = false;
        CompiledGlob glob{};
    };
    auto compiled = std::make_shared<std::vector<Entry>>();
    compiled->reserve(patterns.size());
    for (const auto& pattern : patterns) {
        const bool is_glob = is_edit_glob_pattern(pattern);
        compiled->push_back({pattern, is_glob, is_glob ? compile_glob(pattern) : CompiledGlob{}});
    }
    return [compiled = std::move(compiled)](std::string_view path, bool exact_only) {
        for (const auto& entry : *compiled) {
            if (!entry.is_glob) {
                if (entry.raw == path) return true;
            } else if (!exact_only && entry.glob.matches(path)) {
                return true;
            }
        }
        return false;
    };
}

namespace {

std::string_view trim_cmd_ws(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
        text.remove_suffix(1);
    return text;
}

constexpr std::string_view plain_command_chars =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._/-=:+,@%";

bool command_matches_prefix(std::string_view command, std::string_view rule) noexcept {
    command = trim_cmd_ws(command);
    if (rule.empty() || command.empty()) return false;
    if (command == rule) return true;
    if (rule.back() == ' ') return command.starts_with(rule);
    return command.starts_with(rule) && command.size() > rule.size() &&
           std::string_view(" \t<>").find(command[rule.size()]) != std::string_view::npos;
}

struct HeadToken {
    char text[512]{};
    std::size_t len = 0;
    std::size_t raw_end = 0;
    bool had_quote_or_escape = false;
    bool truncated = false;
};

HeadToken read_head_token(std::string_view command, CommandSyntax syntax) noexcept {
    HeadToken out;
    std::size_t i = 0;
    bool in_single = false;
    bool in_double = false;
    const auto push = [&](char ch) noexcept {
        if (out.len < sizeof(out.text)) out.text[out.len++] = ch;
        else out.truncated = true;
    };
    while (i < command.size()) {
        const char ch = command[i];
        if (!in_single && !in_double && (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '<' || ch == '>'))
            break;
        if (syntax == CommandSyntax::Posix && !in_single && ch == '\\' && i + 1 < command.size()) {
            out.had_quote_or_escape = true;
            ++i;
            push(command[i++]);
            continue;
        }
        if (!in_double && ch == '\'') {
            out.had_quote_or_escape = true;
            in_single = !in_single;
            ++i;
            continue;
        }
        if (!in_single && ch == '"') {
            out.had_quote_or_escape = true;
            in_double = !in_double;
            ++i;
            continue;
        }
        push(ch);
        ++i;
    }
    out.raw_end = i;
    return out;
}

bool is_env_assignment_token(std::string_view token) noexcept {
    const auto eq = token.find('=');
    if (eq == token.npos || eq == 0) return false;
    const auto name = token.substr(0, eq);
    return valid_env_name(name);
}

bool matches_normalized_head(std::string_view head, std::string_view rest, std::string_view rule) noexcept {
    if (head.empty() || rule.empty()) return false;
    const auto sp = rule.find_first_of(" \t");
    const auto rule_head = sp == rule.npos ? rule : rule.substr(0, sp);
    if (head != rule_head) return false;
    if (sp == rule.npos)
        return rest.empty() || std::string_view(" \t<>").find(rest.front()) != std::string_view::npos;
    if (rest.empty() || (rest.front() != ' ' && rest.front() != '\t')) return false;
    auto rule_rest = rule.substr(sp);
    while (!rule_rest.empty() && (rule_rest.front() == ' ' || rule_rest.front() == '\t')) rule_rest.remove_prefix(1);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
    if (rule_rest.empty()) return true;
    return command_matches_prefix(rest, rule_rest);
}

std::string_view skip_wrapper_options(std::string_view head, std::string_view rest, CommandSyntax syntax) noexcept {
    bool stop_flags = false;
    for (int i = 0; i < 16; ++i) {
        rest = trim_cmd_ws(rest);
        if (rest.empty()) break;
        const auto tok = read_head_token(rest, syntax);
        if (tok.truncated || tok.raw_end == 0) break;
        const std::string_view word(tok.text, tok.len);
        const auto next = rest.substr(tok.raw_end);
        if (head == "env" && is_env_assignment_token(word)) {
            rest = next;
            continue;
        }
        if (stop_flags) break;
        if (word == "--") {
            rest = next;
            stop_flags = true;
            continue;
        }
        if (head == "env") {
            if (word == "-i" || word == "-0") {
                rest = next;
                continue;
            }
            if (word == "-u" || word == "-C" || word == "-S") {
                const auto after = trim_cmd_ws(next);
                const auto arg = read_head_token(after, syntax);
                if (arg.raw_end == 0) break;
                rest = after.substr(arg.raw_end);
                continue;
            }
        } else if (head == "command") {
            if (word == "-p" || word == "-v" || word == "-V") {
                rest = next;
                continue;
            }
        } else if (head == "exec") {
            if (word == "-c" || word == "-l") {
                rest = next;
                continue;
            }
            if (word == "-a") {
                const auto after = trim_cmd_ws(next);
                const auto arg = read_head_token(after, syntax);
                if (arg.raw_end == 0) break;
                rest = after.substr(arg.raw_end);
                continue;
            }
        } else if (head == "time") {
            if (word == "-p") {
                rest = next;
                continue;
            }
        }
        break;
    }
    return trim_cmd_ws(rest);
}

// Harden deny-rule matching against env assignments, wrapper commands, quotes, and path-qualified binaries.
// 加固拒绝规则匹配，防止通过环境变量前缀、包装命令、引号或绝对路径二进制绕过。
bool command_matches_deny_segment(std::string_view command, std::string_view rule, CommandSyntax syntax) noexcept {
    if (rule.empty()) return false;
    auto current = trim_cmd_ws(command);
    if (current.empty()) return false;
    const bool rule_has_sep = rule.find('/') != rule.npos ||
                              (syntax == CommandSyntax::PowerShell && rule.find('\\') != rule.npos);
    for (int depth = 0; depth < 16 && !current.empty(); ++depth) {
        if (command_matches_prefix(current, rule)) return true;
        const auto tok = read_head_token(current, syntax);
        if (tok.truncated || tok.raw_end == 0) return false;
        const std::string_view head(tok.text, tok.len);
        const auto rest = current.substr(tok.raw_end);
        if (syntax == CommandSyntax::Posix && is_env_assignment_token(head)) {
            current = trim_cmd_ws(rest);
            continue;
        }
        if (tok.had_quote_or_escape && matches_normalized_head(head, rest, rule)) return true;
        std::string_view base = head;
        const auto sep = syntax == CommandSyntax::PowerShell ? head.find_last_of("/\\") : head.rfind('/');
        if (sep != head.npos && sep + 1 < head.size()) {
            base = head.substr(sep + 1);
            if (!rule_has_sep && matches_normalized_head(base, rest, rule)) return true;
        }
        if (base == "env" || base == "command" || base == "exec" ||
            base == "nohup" || base == "time" || base == "builtin") {
            const auto next = skip_wrapper_options(base, rest, syntax);
            if (next.size() < current.size()) {
                current = next;
                continue;
            }
        }
        return false;
    }
    return false;
}

// Walk nested command groups once. Stop conservatively if the nesting limit is exceeded.
// 单次遍历嵌套命令组，超过嵌套深度限制时保守拒绝。
bool matches_group(std::string_view command, std::string_view rule, std::size_t& pos,
                   CommandSyntax syntax, char close = 0, unsigned depth = 0) noexcept {
    if (depth > 16) return true;
    auto start = pos;
    bool quoted = false;
    const auto matches = [&](std::size_t end) {
        return command_matches_deny_segment(command.substr(start, end - start), rule, syntax);
    };
    while (pos < command.size()) {
        const auto index = pos++;
        const char ch = command[index];
        if (!quoted && ch == close) return matches(index);
        if (syntax == CommandSyntax::Posix && ch == '\\' && pos < command.size()) {
            ++pos;
            continue;
        }
        if (!quoted && ch == '\'') {
            const auto end = command.find('\'', pos);
            pos = end == command.npos ? command.size() : end + 1;
            continue;
        }
        if (ch == '"') {
            quoted = !quoted;
            continue;
        }
        const bool substitution = ch == '$' && pos < command.size() && command[pos] == '(';
        if (substitution || (!quoted && (ch == '(' || ch == '{'))) {
            if (substitution) ++pos;
            if (matches_group(command, rule, pos, syntax, ch == '{' ? '}' : ')', depth + 1)) return true;
            continue;
        }
        if (ch == '`') {
            if (syntax == CommandSyntax::PowerShell) {
                if (pos < command.size()) ++pos;
            } else if (matches_group(command, rule, pos, syntax, '`', depth + 1)) {
                return true;
            }
            continue;
        }
        if (!quoted && (ch == ';' || ch == '\n' || ch == '\r' || ch == '|' || ch == '&')) {
            if (matches(index)) return true;
            start = pos;
        }
    }
    return matches(pos);
}

} // namespace（匿名命名空间）

bool command_matches_rule(std::string_view command, std::string_view rule, CommandSyntax syntax) noexcept {
    if (rule.empty()) return false;
    if (command_matches_deny_segment(command, rule, syntax)) return true;
    std::size_t pos = 0;
    return matches_group(command, rule, pos, syntax);
}

bool command_allowed_by_rule(std::string_view command, std::string_view rule) noexcept {
    if (!command_matches_prefix(command, rule)) return false;
    command = trim_cmd_ws(command);
    if (command == rule) return true;
    // Only extend prefixes with plain words. Shell syntax needs a complete rule or confirmation.
    // 仅用简单参数扩展前缀；含 Shell 语法的命令需要完整规则或人工确认。
    return command.find_first_not_of(plain_command_chars) == command.npos;
}

bool command_allowed_by_rules(std::string_view command, const std::vector<std::string>& allow_rules,
                              bool exact_only) noexcept {
    if (allow_rules.empty()) return false;
    if (exact_only) {
        return std::ranges::any_of(allow_rules, [&](const auto& rule) { return command == rule; });
    }
    const auto matches_any = [&](std::string_view segment) noexcept {
        return std::ranges::any_of(allow_rules, [&](const auto& rule) {
            return command_allowed_by_rule(segment, rule);
        });
    };
    if (matches_any(command)) return true;

    // Every top-level segment must be plain and independently allowed. Exact rules were checked above.
    // 每个顶层片段都必须是简单命令并单独命中放行规则，完整命令规则已在上方检查。
    constexpr std::size_t max_segments = 16;
    std::size_t count = 0;
    while (!command.empty()) {
        const auto end = command.find_first_of(";&|\n");
        const auto segment = trim_cmd_ws(command.substr(0, end));
        if (++count > max_segments || segment.empty() ||
            segment.find_first_not_of(plain_command_chars) != segment.npos || !matches_any(segment)) return false;
        if (end == command.npos) return count > 1;
        const auto op = command[end];
        command.remove_prefix(end + 1);
        if (op == '&' || op == '|') {
            if (!command.starts_with(op)) return false;
            command.remove_prefix(1);
        }
    }
    return false;
}

} // namespace mint（命名空间结束）
