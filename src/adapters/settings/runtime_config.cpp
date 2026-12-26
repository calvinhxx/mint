#include "settings/runtime_config.h"
#include "settings/env_config.h"
#include "settings/settings.h"
#include "settings/user_config.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

constexpr std::size_t max_active_skills = 4;

std::string env_or_config_source(const char* env_key, bool configured) {
    if (env_string(env_key)) return env_key;
    return configured ? "config.json" : "default";
}

ConfigValue<std::size_t> resolve_count(const char* env_key, std::size_t base,
                                       const std::optional<std::size_t>& configured,
                                       std::size_t minimum, std::size_t maximum) {
    const auto fallback = configured.value_or(base);
    return {env_count(env_key, fallback, minimum, maximum),
            env_or_config_source(env_key, configured.has_value())};
}

} // namespace（匿名命名空间）

ResolvedConfig resolve_runtime_config(const RuntimeConfigInputs& inputs,
                                      const UserConfig& user,
                                      const Settings& settings) {
    ResolvedConfig out;
    out.user_config_loaded = user.loaded;
    out.user_settings_loaded = settings.user_loaded;
    out.project_settings_loaded = settings.project_loaded;
    out.project_trusted = inputs.trust_project;
    out.verification_enabled = inputs.verify_enabled;
    out.delegation_enabled = inputs.delegation;

    // Resolve shell sandbox policy with CLI > ENV > config.json > default precedence.
    // 按 CLI > 环境变量 > config.json > 默认值 顺序解析 Shell 沙箱策略。
    if (inputs.shell_supported) {
        std::string mode;
        std::string origin;
        if (inputs.sandbox) {
            mode = *inputs.sandbox;
            origin = "--sandbox";
        } else if (const auto env = env_string("MINT_SHELL_SANDBOX")) {
            mode = *env;
            origin = "MINT_SHELL_SANDBOX";
        } else if (user.sandbox) {
            mode = *user.sandbox;
            origin = "config.json";
        } else {
            mode = "off";
            origin = "default";
        }
        if (mode != "off" && mode != "workspace-write" && mode != "read-only")
            throw std::runtime_error("Expected shell sandbox mode off, workspace-write or read-only.");
        out.sandbox = {std::move(mode), std::move(origin)};
    } else {
        out.sandbox = {"unavailable", "build"};
    }

    // Resolve web access mode and search limits.
    // 解析联网访问模式与搜索次数上限。
    if (inputs.web) {
        out.web_mode = {"on", "--web"};
    } else if (!inputs.web_fetch_available || user.web_mode == "off") {
        out.web_mode = {"off", user.web_mode ? "config.json" : "default"};
    } else if (user.web_mode == "ask") {
        out.web_mode = {"ask", "config.json"};
    } else {
        out.web_mode = {"auto", user.web_mode ? "config.json" : "default"};
    }
    out.max_web_searches = env_count("MINT_MAX_WEB_SEARCHES", user.max_web_searches.value_or(2),
                                     0, UserConfig::web_search_limit);
    out.web_allow_loopback = env_flag_enabled("MINT_WEB_ALLOW_LOOPBACK");
    out.web_search_url = env_string("MINT_WEB_SEARCH_URL").value_or("");

    // Resolve step, tool-call, parallel-read, and subagent limits.
    // 解析步数、工具调用、并发读取与子代理上限。
    out.max_steps = resolve_count("MINT_MAX_STEPS", inputs.delegate_edit ? 16 : 8,
                                  user.max_steps, 1, UserConfig::step_limit);
    out.max_calls = resolve_count("MINT_MAX_CALLS", inputs.delegate_edit ? 32 : 16,
                                  user.max_calls, 0, UserConfig::tool_call_limit);
    out.max_parallel_reads = resolve_count("MINT_MAX_PARALLEL_READS", 4,
                                           user.max_parallel_reads, 1, 8);
    out.max_subagents = resolve_count("MINT_MAX_SUBAGENTS", 2,
                                      user.max_subagents, 1, 8);

    out.semantic_summary = inputs.summary_set ? inputs.semantic_summary : (user.summary_mode == "semantic");
    out.run_limit_nano_usd = run_limit_from_env(&user);
    out.default_reasoning_effort = reasoning_effort_from_env(&user);

    // Merge settings.json skills with CLI --skill overrides without duplicates.
    // 合并 settings.json 与命令行 --skill 指定的技能并去重。
    out.skills = settings.skills;
    for (const auto& name : inputs.cli_skills) {
        if (std::ranges::find(out.skills, name) == out.skills.end())
            out.skills.push_back(name);
    }
    if (out.skills.size() > max_active_skills)
        throw std::runtime_error("At most 4 active skills are supported (including settings.json).");

    // Merge settings.json hooks (outside plan mode) with CLI --hook overrides.
    // 非规划模式下合并 settings.json 钩子，并由命令行 --hook 按事件覆盖。
    if (!inputs.plan_only && inputs.shell_supported) out.hooks = settings.hooks;
    for (const auto& [event, cmd] : inputs.cli_hooks) out.hooks[event] = cmd;

    // Resolve external server and hook timeouts only when the corresponding feature can run.
    // 仅在对应能力启用时解析外部服务与钩子超时环境变量。
    if (!out.hooks.empty() && inputs.shell_supported)
        out.hook_timeout_seconds = env_count("MINT_HOOK_TIMEOUT_SECONDS", 5, 1, 30);
    if (!inputs.plan_only && inputs.shell_supported)
        out.default_lsp_timeout_seconds = env_count("MINT_LSP_TIMEOUT_SECONDS", 15, 1, 60);
    if (!inputs.plan_only)
        out.default_mcp_timeout_seconds = env_count("MINT_MCP_TIMEOUT_SECONDS", 15, 1, 60);

    return out;
}

std::string format_configuration(const ResolvedConfig& resolved) {
    const auto loaded = [](bool value) { return value ? "loaded" : "absent"; };
    std::string result = "User config.json  ";
    result += loaded(resolved.user_config_loaded);
    result += "\nUser settings.json  ";
    result += loaded(resolved.user_settings_loaded);
    result += "\nProject settings.json  ";
    result += loaded(resolved.project_settings_loaded);
    result += resolved.project_trusted ? "  (trusted)\n" : "  (untrusted)\n";
    const auto add = [&](const char* label, const ConfigValue<std::size_t>& item) {
        result += label;
        result += "  " + std::to_string(item.value) + "  (" + item.source + ")\n";
    };
    add("Max steps", resolved.max_steps);
    add("Max calls", resolved.max_calls);
    add("Parallel reads", resolved.max_parallel_reads);
    if (resolved.delegation_enabled) add("Max subagents", resolved.max_subagents);
    result += "Verification  ";
    result += resolved.verification_enabled ? "enabled\n" : "disabled\n";
    return result;
}

} // namespace mint（命名空间结束）
