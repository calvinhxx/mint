#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

// Non-privileged defaults loaded from ~/.mint/config.json (never grants edit/shell or stores keys).
// 从 ~/.mint/config.json 加载的非特权默认配置（不允许授予 edit/shell 权限或保存密钥）。
struct UserConfig {
    static constexpr std::size_t step_limit = 64;
    static constexpr std::size_t tool_call_limit = 256;
    static constexpr std::size_t web_search_limit = 8;

    bool loaded = false;
    std::optional<std::string> provider;
    std::optional<std::string> model;
    std::optional<std::string> base_url;
    std::optional<std::string> price_per_mtok;
    std::optional<std::string> subagent_provider;
    std::optional<std::string> subagent_model;
    std::optional<std::string> subagent_base_url;
    std::optional<std::string> subagent_price_per_mtok;
    std::optional<std::string> summary_mode;
    std::optional<std::string> sandbox;
    std::optional<std::string> web_mode;
    std::optional<std::size_t> max_web_searches;
    std::optional<std::size_t> max_steps;
    std::optional<std::size_t> max_calls;
    std::optional<std::size_t> max_parallel_reads;
    std::optional<std::size_t> max_subagents;
    std::optional<std::uint64_t> max_output_tokens;
    std::optional<std::uint64_t> turn_input_tokens;
    std::optional<std::uint64_t> turn_output_tokens;
    std::optional<std::string> turn_usd;
    std::optional<std::string> summary_usd;
    std::optional<std::string> run_usd;
    std::optional<std::size_t> max_retries;
    std::optional<std::string> reasoning_effort;
    std::vector<std::string> favorite_models{};
    std::vector<std::string> keychain_providers{};
};

UserConfig parse_user_config(std::string_view text);
UserConfig load_user_config();
std::string change_model_preference(std::string_view config, std::string_view action,
                                    std::string_view provider, std::string_view model);
bool keychain_supported() noexcept;
std::string_view keychain_backend_name() noexcept;
void store_provider_key(std::string_view provider, std::string_view key);
void delete_provider_key(std::string_view provider);

std::size_t budget_env_count(const char* name, std::size_t fallback,
                             std::size_t minimum, std::size_t maximum);
std::optional<std::uint64_t> run_limit_from_env(const UserConfig* config = nullptr);
std::string reasoning_effort_from_env(const UserConfig* config = nullptr);

} // namespace mint（命名空间结束）
