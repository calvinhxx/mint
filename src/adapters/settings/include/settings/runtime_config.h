#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mint {

struct Settings;
struct UserConfig;

// Resolved configuration value paired with the source label shown by /config and /permissions.
// 已解析的配置值及其来源标签（用于 /config 和 /permissions 展示）。
template<class T>
struct ConfigValue {
    T value{};
    std::string source;
};

// Non-filesystem CLI and capability inputs fed into resolve_runtime_config().
// 传入 resolve_runtime_config() 的命令行与运行能力输入。
struct RuntimeConfigInputs {
    std::optional<std::string> sandbox;
    bool web = false;
    bool summary_set = false;
    bool semantic_summary = false;
    bool delegate_edit = false;
    bool delegation = false;
    bool verify_enabled = false;
    bool plan_only = false;
    bool shell_supported = false;
    bool web_fetch_available = false;
    bool trust_project = false;
    std::vector<std::string> cli_skills;
    std::map<std::string, std::string> cli_hooks;
};

// Unified runtime configuration resolved with CLI > ENV > config/settings > default precedence.
// 按 CLI > 环境变量 > config/settings > 默认值 优先级统一解析的运行时配置。
struct ResolvedConfig {
    ConfigValue<std::string> sandbox;
    ConfigValue<std::string> web_mode;
    std::size_t max_web_searches = 2;
    bool web_allow_loopback = false;
    std::string web_search_url;
    ConfigValue<std::size_t> max_steps;
    ConfigValue<std::size_t> max_calls;
    ConfigValue<std::size_t> max_parallel_reads;
    ConfigValue<std::size_t> max_subagents;
    bool semantic_summary = false;
    std::optional<std::uint64_t> run_limit_nano_usd;
    std::string default_reasoning_effort;
    std::size_t default_mcp_timeout_seconds = 15;
    std::size_t default_lsp_timeout_seconds = 15;
    std::size_t hook_timeout_seconds = 5;
    std::vector<std::string> skills;
    std::map<std::string, std::string> hooks;
    bool user_config_loaded = false;
    bool user_settings_loaded = false;
    bool project_settings_loaded = false;
    bool project_trusted = false;
    bool verification_enabled = false;
    bool delegation_enabled = false;
};

ResolvedConfig resolve_runtime_config(const RuntimeConfigInputs& inputs,
                                      const UserConfig& user,
                                      const Settings& settings);
std::string format_configuration(const ResolvedConfig& resolved);

} // namespace mint（命名空间结束）
