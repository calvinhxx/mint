#include "settings/env_config.h"
#include "settings/user_config.h"
#include "core/reasoning.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint {
namespace {

[[noreturn]] void invalid_value(const char* name) {
    throw std::runtime_error(std::string("Invalid value for ") + name);
}

std::uint64_t parse_uint(const char* name, std::string_view text) {
    if (text.empty()) invalid_value(name);
    std::uint64_t value{};
    const auto end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || ptr != end) invalid_value(name);
    return value;
}

} // namespace（匿名命名空间）

std::optional<std::string> env_string(const char* name) {
    const auto* value = std::getenv(name);
    if (!value) return std::nullopt;
    return std::string(value);
}

std::optional<std::string> env_non_empty(const char* name) {
    const auto* value = std::getenv(name);
    if (!value || !*value) return std::nullopt;
    return std::string(value);
}

bool env_flag_enabled(const char* name) noexcept {
    const auto* value = std::getenv(name);
    return value && std::string_view(value) == "1";
}

std::uint64_t parse_decimal_scaled(const char* name, std::string_view text,
                                   std::uint64_t scale, std::uint64_t maximum) {
    const auto dot = text.find('.');
    const auto whole = parse_uint(name, text.substr(0, dot));
    if (whole > maximum) invalid_value(name);
    auto value = whole * scale;
    if (dot == text.npos) return value;
    const auto fraction = text.substr(dot + 1);
    if (fraction.empty()) invalid_value(name);
    for (const char digit : fraction) {
        scale /= 10;
        if (!scale || digit < '0' || digit > '9' || (whole == maximum && digit != '0'))
            invalid_value(name);
        value += static_cast<std::uint64_t>(digit - '0') * scale;
    }
    return value;
}

std::size_t env_count(const char* name, std::size_t fallback,
                      std::size_t minimum, std::size_t maximum) {
    const auto* text = std::getenv(name);
    if (!text) return fallback;
    const auto value = parse_uint(name, text);
    if (value < minimum || value > maximum) invalid_value(name);
    return static_cast<std::size_t>(value);
}

std::size_t budget_env_count(const char* name, std::size_t fallback,
                             std::size_t minimum, std::size_t maximum) {
    return env_count(name, fallback, minimum, maximum);
}

std::optional<std::uint64_t> env_usd(const char* name, const std::optional<std::string>& configured) {
    if (const auto* text = std::getenv(name)) return parse_decimal_scaled(name, text, 1'000'000'000, 1000);
    if (configured) return parse_decimal_scaled(name, *configured, 1'000'000'000, 1000);
    return std::nullopt;
}

ParsedPriceSpec parse_price_spec(const char* name, std::string_view text) {
    const auto first = text.find(',');
    if (first == text.npos) invalid_value(name);
    const auto second = text.find(',', first + 1);
    if (second == text.npos) invalid_value(name);
    // One dollar per million tokens equals 1,000 nanodollars per token.
    // 每百万 token 一美元，相当于每个 token 一千纳美元。
    const auto rate = [name](std::string_view field) {
        return parse_decimal_scaled(name, field, 1000, maximum_price_rate / 1000);
    };
    const auto third = text.find(',', second + 1);
    ParsedPriceSpec spec{rate(text.substr(0, first)), rate(text.substr(first + 1, second - first - 1)),
                         rate(text.substr(second + 1, third - second - 1)), 0};
    if (third != text.npos) {
        spec.write = rate(text.substr(third + 1));
        if (!spec.write && !spec.free()) invalid_value(name);
    }
    if (!spec.free() && (!spec.input || !spec.output || spec.cached > spec.input ||
                         std::max(spec.input, spec.write) > maximum_price_rate ||
                         spec.output > maximum_price_rate)) {
        invalid_value(name);
    }
    return spec;
}

std::string read_mcp_bearer_token(std::string_view server_name, const std::string& env_name) {
    const auto* raw_token = std::getenv(env_name.c_str());
    if (!raw_token || !*raw_token) {
        throw std::runtime_error("MCP server '" + std::string(server_name) +
                                 "' requires environment variable " + env_name + ".");
    }
    const std::string_view token(raw_token);
    if (token.size() > 1024 || token.find_first_of("\r\n\0", 0, 3) != token.npos) {
        throw std::runtime_error("MCP server '" + std::string(server_name) +
                                 "' bearer token environment variable is invalid.");
    }
    return std::string(token);
}

std::optional<std::uint64_t> run_limit_from_env(const UserConfig* config) {
    return env_usd("MINT_RUN_USD", config ? config->run_usd : std::nullopt);
}

std::string reasoning_effort_from_env(const UserConfig* config) {
    if (const auto* text = std::getenv("MINT_REASONING_EFFORT"); text && *text) {
        const std::string_view value(text);
        if (!parse_reasoning_effort(value)) invalid_value("MINT_REASONING_EFFORT");
        return std::string(value);
    }
    if (config && config->reasoning_effort) return *config->reasoning_effort;
    return {};
}

} // namespace mint（命名空间结束）
