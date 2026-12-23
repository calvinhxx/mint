#include "logging/log.h"
#include "options.h"

#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/logger.h>

#ifdef _WIN32
#include <spdlog/sinks/msvc_sink.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace mint::logging {
namespace {

namespace fs = std::filesystem;

constexpr const char* kLoggerName = "mint";

std::mutex g_mutex;
std::shared_ptr<spdlog::logger> g_logger;
std::atomic<Level> g_default_level{Level::Warn};
std::atomic<Level> g_level{Level::Warn};
std::atomic<bool> g_initialized{false};
std::atomic<Level> g_threshold{Level::Off};

spdlog::level::level_enum to_spdlog_level(Level value) noexcept {
    switch (value) {
    case Level::Trace: return spdlog::level::trace;
    case Level::Debug: return spdlog::level::debug;
    case Level::Info: return spdlog::level::info;
    case Level::Warn: return spdlog::level::warn;
    case Level::Error: return spdlog::level::err;
    case Level::Critical: return spdlog::level::critical;
    case Level::Off: return spdlog::level::off;
    }
    return spdlog::level::warn;
}

std::shared_ptr<spdlog::logger> create_logger(const InitializationOptions& options, Level effective_level) {
    std::vector<spdlog::sink_ptr> sinks;
    if (options.enable_stderr) {
        sinks.push_back(std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
    }
    const auto file_path = options.log_file_path.empty() ? detail::configured_file() : options.log_file_path;
#ifdef _WIN32
    // Keep silent CLI runs free of debug-output overhead when no sink is requested.
    // 未请求任何输出目标时保持 Windows CLI 静默，避免触发调试输出开销。
    if (options.enable_stderr || !file_path.empty()) {
        sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
    }
#endif
    if (!file_path.empty() && effective_level != Level::Off) {
        try {
            if (file_path.has_parent_path()) {
                std::error_code ec;
                fs::create_directories(file_path.parent_path(), ec);
                if (ec) {
                    throw std::filesystem::filesystem_error("Cannot create log directory", file_path.parent_path(), ec);
                }
            }
            // spdlog keeps the active file plus max_rotated_files numbered backups,
            // so the on-disk total is max_rotated_files + 1.
            // spdlog 保留当前文件加 max_rotated_files 个编号备份，
            // 磁盘文件总数为 max_rotated_files + 1。
            const auto max_file_size = std::max<std::size_t>(options.max_file_size_bytes, 1024);
            const auto max_files = std::max<std::size_t>(options.max_rotated_files, 1);
            sinks.push_back(
                std::make_shared<spdlog::sinks::rotating_file_sink_mt>(file_path.string(), max_file_size, max_files));
        } catch (const std::exception& ex) {
            std::fprintf(stderr, "spdlog: failed to open log file: %s\n", ex.what());
        }
    }

    auto created = std::make_shared<spdlog::logger>(kLoggerName, sinks.begin(), sinks.end());
    created->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%n] [%l] [%s:%#] %v");
    // Flush from info up so lifecycle lines persist immediately and abnormal exits do not lose them.
    // 从 info 起即刷盘，确保生命周期日志实时落盘且异常退出不会丢失。
    created->flush_on(spdlog::level::info);
    // The host owns the spdlog registry and default logger. Mint keeps its logger private.
    // spdlog 注册表和默认日志器归宿主管理，Mint 仅持有自己的日志器。
    return created;
}

void apply_level(Level value) {
    g_logger->set_level(to_spdlog_level(value));
    g_level.store(value, std::memory_order_release);
    g_threshold.store(g_logger->sinks().empty() ? Level::Off : value, std::memory_order_release);
}

std::shared_ptr<spdlog::logger> active_logger() {
    const std::lock_guard lock(g_mutex);
    return g_logger;
}

} // namespace（匿名命名空间）

void initialize(const InitializationOptions& options) {
    const auto effective = detail::configured_level(options.default_level);
    const auto file_path = options.log_file_path.empty() ? detail::configured_file() : options.log_file_path;
    const bool wants_sink = options.enable_stderr || (!file_path.empty() && effective != Level::Off);
    const std::lock_guard lock(g_mutex);
    if (!g_logger || (g_logger->sinks().empty() && wants_sink))
        g_logger = create_logger(options, effective);
    g_default_level.store(options.default_level, std::memory_order_release);
    apply_level(effective);
    g_initialized.store(true, std::memory_order_release);
}

void shutdown() {
    std::shared_ptr<spdlog::logger> previous;
    {
        const std::lock_guard lock(g_mutex);
        g_threshold.store(Level::Off, std::memory_order_release);
        g_level.store(g_default_level.load(std::memory_order_acquire), std::memory_order_release);
        g_initialized.store(false, std::memory_order_release);
        previous = std::move(g_logger);
    }
    if (previous) previous->flush();
}

void flush() {
    if (const auto logger = active_logger()) logger->flush();
}

bool is_initialized() noexcept {
    return g_initialized.load(std::memory_order_acquire);
}

bool should_log(Level value) noexcept {
    return value < Level::Off && value >= g_threshold.load(std::memory_order_acquire);
}

Level level() noexcept {
    return g_initialized.load(std::memory_order_acquire)
               ? g_level.load(std::memory_order_acquire)
               : g_default_level.load(std::memory_order_acquire);
}

void set_level(Level value) {
    const std::lock_guard lock(g_mutex);
    if (g_logger) apply_level(value);
}

void log(Level value, const char* file, int line, const char* function, std::string_view message) {
    if (!should_log(value)) return;
    if (const auto logger = active_logger())
        logger->log(spdlog::source_loc(file ? file : "", line, function ? function : ""), to_spdlog_level(value),
                    "{}", message);
}

void log(Level value, const char* file, int line, const char* function, const char* message) {
    log(value, file, line, function, message ? std::string_view(message) : std::string_view{});
}

} // namespace mint::logging（命名空间结束）
