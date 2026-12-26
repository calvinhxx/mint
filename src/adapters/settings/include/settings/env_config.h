#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mint {

struct UserConfig;

// Parsed USD-per-million-tokens pricing specification stored in integer nanodollars per token.
// 以每 token 整数纳美元表示的美元/百万 token 定价规格。
struct ParsedPriceSpec {
    std::uint64_t input = 0;
    std::uint64_t cached = 0;
    std::uint64_t output = 0;
    std::uint64_t write = 0;

    bool free() const noexcept { return !input && !cached && !output && !write; }
};

inline constexpr std::uint64_t maximum_price_rate = 10'000'000;

// Read an environment variable, preserving empty values as present (empty string).
// 读取环境变量，并将已设为空串的变量与未设置区分开。
std::optional<std::string> env_string(const char* name);

// Read a non-empty environment variable, returning std::nullopt when unset or empty.
// 读取非空环境变量；未设置或为空串时返回 std::nullopt。
std::optional<std::string> env_non_empty(const char* name);

// Return true only when the environment variable is exactly "1".
// 仅当环境变量值严格为 "1" 时返回 true。
bool env_flag_enabled(const char* name) noexcept;

// Parse an unsigned integer environment variable within [minimum, maximum], or return fallback.
// 解析位于 [minimum, maximum] 范围内的无符号整数环境变量，未设置时返回 fallback。
std::size_t env_count(const char* name, std::size_t fallback,
                      std::size_t minimum, std::size_t maximum);

// Backward-compatible alias for env_count.
// env_count 的向后兼容别名。
std::size_t budget_env_count(const char* name, std::size_t fallback,
                             std::size_t minimum, std::size_t maximum);

// Parse a decimal string scaled by scale without floating-point rounding.
// 无浮点舍入地将十进制文本按 scale 缩放解析为整数。
std::uint64_t parse_decimal_scaled(const char* name, std::string_view text,
                                   std::uint64_t scale, std::uint64_t maximum);

// Resolve a USD limit from env or optional config string as nanodollars.
// 从环境变量或配置字符串解析美元上限（单位：纳美元）。
std::optional<std::uint64_t> env_usd(const char* name, const std::optional<std::string>& configured);

// Parse a 3-or-4-field USD/Mtok CSV price override.
// 解析 3 段或 4 段逗号分隔的美元/百万 token 价格覆盖配置。
ParsedPriceSpec parse_price_spec(const char* name, std::string_view text);

// Read and validate an MCP server's Bearer token from the configured environment variable.
// 从指定环境变量读取并校验 MCP 服务的 Bearer 令牌。
std::string read_mcp_bearer_token(std::string_view server_name, const std::string& env_name);

std::optional<std::uint64_t> run_limit_from_env(const UserConfig* config = nullptr);
std::string reasoning_effort_from_env(const UserConfig* config = nullptr);

} // namespace mint（命名空间结束）
