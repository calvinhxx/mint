#include "options.h"
#include "platform/paths.h"

#include <cstdlib>

namespace mint::logging {
namespace {
constexpr auto level_variable = "SPDLOG_LEVEL";

bool matches(std::string_view value, std::string_view lowercase) noexcept {
    if (value.size() != lowercase.size()) return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if ((c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c) != lowercase[i]) return false;
    }
    return true;
}
} // namespace（匿名命名空间）

Level level_from_name(std::string_view name, Level fallback) noexcept {
    constexpr auto spaces = " \t\r\n";
    const auto first = name.find_first_not_of(spaces);
    if (first == name.npos) return fallback;
    name = name.substr(first, name.find_last_not_of(spaces) - first + 1);
    if (matches(name, "trace")) return Level::Trace;
    if (matches(name, "debug")) return Level::Debug;
    if (matches(name, "info")) return Level::Info;
    if (matches(name, "warn") || matches(name, "warning")) return Level::Warn;
    if (matches(name, "error") || matches(name, "err")) return Level::Error;
    if (matches(name, "critical") || matches(name, "fatal")) return Level::Critical;
    if (matches(name, "off")) return Level::Off;
    return fallback;
}

Level detail::configured_level(Level fallback) noexcept {
    const auto* value = std::getenv(level_variable);
    return value ? level_from_name(value, fallback) : fallback;
}

std::filesystem::path detail::configured_file() {
    return platform::environment_path("SPDLOG_FILE").value_or(std::filesystem::path{});
}

InitializationOptions cli_options() {
    InitializationOptions options;
    options.log_file_path = detail::configured_file();
    const auto* level = std::getenv(level_variable);
    // File logging keeps stderr clean. With neither setting the CLI stays silent.
    // 指定文件时不向标准错误输出日志，未配置时 CLI 保持静默。
    options.enable_stderr = options.log_file_path.empty() && level && *level &&
                            level_from_name(level, Level::Off) != Level::Off;
    if (!options.log_file_path.empty()) options.default_level = Level::Info;
    return options;
}

std::filesystem::path default_log_file_path() {
    const auto home = platform::mint_home();
    if (!home || !home->is_absolute()) return {};
    return home->lexically_normal() / "logs" / "mint.log";
}

} // namespace mint::logging（命名空间结束）
