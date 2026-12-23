#include "logging/log.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <filesystem>
#include <set>
#include <string>

namespace {

namespace fs = std::filesystem;
namespace logging = mint::logging;

using mint::test::check;
using mint::test::read_bytes;

std::size_t count_occurrences(const std::string& text, const std::string& needle) {
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

void uninitialized_is_quiet() {
    logging::shutdown();
    check(!logging::is_initialized(), "Logger should start uninitialized");
    check(!logging::should_log(logging::Level::Critical), "Uninitialized logger should reject all levels");
    bool evaluated = false;
    MINT_LOG_WARN([&] {
        evaluated = true;
        return "should not evaluate";
    }());
    check(!evaluated, "Inactive log macro must not evaluate message expression");
    check(!logging::is_initialized(), "Logging call must not auto-initialize logger");
}

void level_from_name_variants() {
    using logging::Level;
    using logging::level_from_name;
    check(level_from_name("trace", Level::Warn) == Level::Trace, "trace");
    check(level_from_name(" DEBUG \t", Level::Warn) == Level::Debug, "trimmed debug");
    check(level_from_name("Info", Level::Warn) == Level::Info, "mixed-case info");
    check(level_from_name("warn", Level::Info) == Level::Warn, "warn");
    check(level_from_name("WARNING", Level::Info) == Level::Warn, "warning alias");
    check(level_from_name("error", Level::Info) == Level::Error, "error");
    check(level_from_name("err", Level::Info) == Level::Error, "err alias");
    check(level_from_name("critical", Level::Info) == Level::Critical, "critical");
    check(level_from_name("FATAL", Level::Info) == Level::Critical, "fatal alias");
    check(level_from_name("off", Level::Info) == Level::Off, "off");
    check(level_from_name("not-a-level", Level::Warn) == Level::Warn, "unknown fallback");
    check(level_from_name("", Level::Error) == Level::Error, "empty fallback");
}

void environment_level_controls_logger() {
    const mint::test::EnvVar level_guard("SPDLOG_LEVEL", "debug");
    const mint::test::EnvVar file_guard("SPDLOG_FILE");

    logging::shutdown();
    logging::InitializationOptions options;
    options.enable_stderr = false;
    logging::initialize(options);

    check(logging::is_initialized(), "Logger should be initialized");
    check(logging::level() == logging::Level::Debug, "SPDLOG_LEVEL=debug should control logger level");
    logging::shutdown();
}

void invalid_environment_level_falls_back_to_default() {
    const mint::test::EnvVar level_guard("SPDLOG_LEVEL");
    const mint::test::EnvVar file_guard("SPDLOG_FILE");
    level_guard.set("not-a-level");

    logging::shutdown();
    logging::InitializationOptions options;
    options.enable_stderr = false;
    options.default_level = logging::Level::Warn;
    logging::initialize(options);

    check(logging::level() == logging::Level::Warn, "Invalid SPDLOG_LEVEL must fall back to default");
    logging::shutdown();
}

void repeated_initialization_does_not_duplicate_sinks() {
    const mint::test::EnvVar level_guard("SPDLOG_LEVEL");
    const mint::test::EnvVar file_guard("SPDLOG_FILE");
    mint::test::TempDir dir("log-idempotent");
    const fs::path log_path = dir.path / "project-logging.log";

    level_guard.set("warn");
    file_guard.set(log_path);

    logging::shutdown();
    logging::InitializationOptions options;
    options.enable_stderr = false;
    logging::initialize(options);
    logging::initialize(options);

    MINT_LOG_WARN("project logging idempotent smoke");
    logging::flush();
    logging::shutdown();

    const std::string text = read_bytes(log_path);
    check(count_occurrences(text, "project logging idempotent smoke") == 1,
          "Repeated initialization must not duplicate sinks");
}

void all_levels_write_to_configured_log_file() {
    const mint::test::EnvVar level_guard("SPDLOG_LEVEL");
    const mint::test::EnvVar file_guard("SPDLOG_FILE");
    mint::test::TempDir dir("log-levels");
    const fs::path log_path = dir.path / "nested" / "all-levels.log";

    level_guard.set("trace");
    file_guard.set(log_path);

    logging::shutdown();
    logging::InitializationOptions options;
    options.enable_stderr = false;
    logging::initialize(options);

    MINT_LOG_TRACE("sample level=trace");
    MINT_LOG_DEBUG("sample level=debug");
    MINT_LOG_INFO("sample level=info");
    MINT_LOG_WARN("sample level=warn");
    MINT_LOG_ERROR("sample level=error");
    MINT_LOG_CRITICAL("sample level=critical");
    logging::flush();
    logging::shutdown();

    const std::string text = read_bytes(log_path);
    for (const char* token : {"[mint]", "[trace]", "[debug]", "[info]", "[warning]", "[error]", "[critical]",
                              "[logging_test.cpp:", "sample level=trace", "sample level=debug", "sample level=info",
                              "sample level=warn", "sample level=error", "sample level=critical"}) {
        check(text.find(token) != std::string::npos, token);
    }
}

void rotation_keeps_at_most_three_files_on_disk() {
    const mint::test::EnvVar level_guard("SPDLOG_LEVEL");
    const mint::test::EnvVar file_guard("SPDLOG_FILE");
    mint::test::TempDir dir("log-rotate");

    logging::shutdown();
    logging::InitializationOptions options;
    options.enable_stderr = false;
    options.log_file_path = dir.path / "rotation.log";
    // A tiny size cap forces several rotations from a short burst of lines.
    // 极小的尺寸上限让一小段日志即可触发多次轮转。
    options.max_file_size_bytes = 1024;
    options.max_rotated_files = 2;
    logging::initialize(options);

    const std::string padding(80, 'x');
    for (int i = 0; i < 200; ++i) {
        MINT_LOG_WARN("rotation filler line=" + std::to_string(i) + " padding=" + padding);
    }
    logging::flush();
    logging::shutdown();

    std::set<std::string> files;
    for (const auto& entry : fs::directory_iterator(dir.path)) {
        if (entry.is_regular_file()) files.insert(entry.path().filename().string());
    }
    check(files.size() == 3, "Rotation must keep at most three files");
    check(files.contains("rotation.log") && files.contains("rotation.1.log") && files.contains("rotation.2.log"),
          "Expected rotation.log, rotation.1.log, and rotation.2.log");
}

void default_log_file_path_uses_mint_home() {
    const mint::test::EnvVar home_guard("MINT_HOME");
#ifdef _WIN32
    constexpr const char* kProfileVar = "USERPROFILE";
#else
    constexpr const char* kProfileVar = "HOME";
#endif
    const mint::test::EnvVar profile_guard(kProfileVar);
    mint::test::TempDir dir("log-home");

    check(logging::default_log_file_path().empty(), "Unset MINT_HOME and user profile must yield empty log path");

    profile_guard.set(dir.path);
    check(logging::default_log_file_path() == dir.path.lexically_normal() / ".mint" / "logs" / "mint.log",
          "Absolute user profile should resolve default log path under .mint/logs");

    home_guard.set("relative-home");
    check(logging::default_log_file_path().empty(), "Relative MINT_HOME must yield empty log path");

    const fs::path custom = dir.path / "custom-home";
    home_guard.set(custom);
    check(logging::default_log_file_path() == custom.lexically_normal() / "logs" / "mint.log",
          "Absolute MINT_HOME should resolve default log path under logs/mint.log");
}

void cli_options_env_matrix() {
    const mint::test::EnvVar level_guard("SPDLOG_LEVEL");
    const mint::test::EnvVar file_guard("SPDLOG_FILE");
    mint::test::TempDir dir("log-cli-opts");
    const fs::path log_path = dir.path / "cli.log";

    auto opts = logging::cli_options();
    check(!opts.enable_stderr && opts.log_file_path.empty() && opts.default_level == logging::Level::Warn,
          "Default CLI options must disable stderr and file logging");

    file_guard.set(log_path);
    opts = logging::cli_options();
    check(!opts.enable_stderr && opts.log_file_path == log_path && opts.default_level == logging::Level::Info,
          "SPDLOG_FILE alone should log info+ to file and keep stderr quiet");

    level_guard.set("debug");
    opts = logging::cli_options();
    check(!opts.enable_stderr && opts.log_file_path == log_path && opts.default_level == logging::Level::Info,
          "SPDLOG_FILE with SPDLOG_LEVEL should keep stderr quiet");
    logging::shutdown();
    logging::initialize(opts);
    check(logging::level() == logging::Level::Debug, "SPDLOG_LEVEL should override CLI file default level");
    logging::shutdown();

    file_guard.set();
    opts = logging::cli_options();
    check(opts.enable_stderr && opts.log_file_path.empty(),
          "SPDLOG_LEVEL=debug without SPDLOG_FILE should enable stderr");

    level_guard.set("off");
    opts = logging::cli_options();
    check(!opts.enable_stderr && opts.log_file_path.empty(),
          "SPDLOG_LEVEL=off without SPDLOG_FILE should disable stderr");

    level_guard.set("   ");
    opts = logging::cli_options();
    check(!opts.enable_stderr && opts.log_file_path.empty(),
          "Whitespace SPDLOG_LEVEL must not enable stderr");

    level_guard.set("not-a-level");
    opts = logging::cli_options();
    check(!opts.enable_stderr && opts.log_file_path.empty(),
          "Invalid SPDLOG_LEVEL must not enable stderr");

    logging::shutdown();
    logging::InitializationOptions init;
    init.enable_stderr = false;
    logging::initialize(init);
    logging::set_level(logging::Level::Debug);
    check(logging::level() == logging::Level::Debug, "set_level should update reported level");
    logging::shutdown();
}

void guard_raii_initializes_and_shuts_down() {
    const mint::test::EnvVar level_guard("SPDLOG_LEVEL");
    const mint::test::EnvVar file_guard("SPDLOG_FILE");
    mint::test::TempDir dir("log-guard");
    const fs::path log_path = dir.path / "guard.log";

    {
        logging::InitializationOptions options;
        options.enable_stderr = false;
        options.default_level = logging::Level::Info;
        options.log_file_path = log_path;
        logging::Guard guard(options);
        check(logging::is_initialized(), "Guard must initialize logger");
        MINT_LOG_INFO("guard smoke");
    }
    check(!logging::is_initialized(), "Guard destructor must shut down logger");
    check(read_bytes(log_path).find("guard smoke") != std::string::npos,
          "Guard destructor must flush pending logs");
}

} // namespace（匿名命名空间）

int main() {
    uninitialized_is_quiet();
    level_from_name_variants();
    environment_level_controls_logger();
    invalid_environment_level_falls_back_to_default();
    repeated_initialization_does_not_duplicate_sinks();
    all_levels_write_to_configured_log_file();
    rotation_keeps_at_most_three_files_on_disk();
    default_log_file_path_uses_mint_home();
    cli_options_env_matrix();
    guard_raii_initializes_and_shuts_down();
}
