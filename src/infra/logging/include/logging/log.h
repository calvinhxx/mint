#pragma once

#include <cstddef>
#include <filesystem>
#include <string_view>

namespace mint::logging {

// Logging severity level shared by MINT_LOG_* macros and the spdlog backend.
// MINT_LOG_* 宏和 spdlog 后端共用的日志级别。
enum class Level { Trace, Debug, Info, Warn, Error, Critical, Off };

// Runtime logging configuration owned by the executable or host.
// 由可执行文件或宿主管理的日志运行时配置。
struct InitializationOptions {
    Level default_level = Level::Warn;
    bool enable_stderr = true;

    // Explicit file path wins; empty falls back to SPDLOG_FILE.
    // 显式文件路径优先；为空时退回到 SPDLOG_FILE 环境变量。
    std::filesystem::path log_file_path;

    // Size-based rotation: a full file shifts into numbered backups
    // (<name>.1, <name>.2, ...); with 2 backups at most 3 files live on disk.
    // 按大小轮转：写满的文件平移为编号备份（<name>.1、<name>.2……）；
    // 保留 2 个备份时磁盘上最多存在 3 个文件。
    std::size_t max_file_size_bytes = 5 * 1024 * 1024;
    std::size_t max_rotated_files = 2;
};

// Build CLI-safe options from SPDLOG_FILE and SPDLOG_LEVEL without altering stderr
// or writing files on disk when neither variable is configured.
// 根据 SPDLOG_FILE 和 SPDLOG_LEVEL 生成适合 CLI 的安全配置；未设置任何变量时
// 不污染 stderr，也不向磁盘写入文件。
InitializationOptions cli_options();

// Initialize the shared logger. If SPDLOG_LEVEL is set and non-empty, it overrides
// options.default_level. Repeated calls update the level without duplicating sinks.
// 初始化共享日志器。若 SPDLOG_LEVEL 已设置且非空，则覆盖 options.default_level。
// 重复调用仅更新级别，不会重复添加输出目标。
void initialize(const InitializationOptions& options = {});
void shutdown();
void flush();

bool is_initialized() noexcept;
bool should_log(Level level) noexcept;
Level level() noexcept;
Level level_from_name(std::string_view name, Level fallback) noexcept;
void set_level(Level level);

// Return <MINT_HOME>/logs/mint.log when MINT_HOME resolves to an absolute path,
// otherwise return an empty path.
// 当 MINT_HOME 解析为绝对路径时返回 <MINT_HOME>/logs/mint.log，否则返回空路径。
std::filesystem::path default_log_file_path();

void log(Level level, const char* file, int line, const char* function, std::string_view message);
void log(Level level, const char* file, int line, const char* function, const char* message);

// RAII scope guard that initializes logging on construction and flushes/shuts down
// on destruction.
// RAII 作用域守卫：构造时初始化日志，析构时刷盘并关闭日志。
class Guard {
public:
    explicit Guard(const InitializationOptions& options = {}) { initialize(options); }
    ~Guard() { shutdown(); }

    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    Guard(Guard&&) = delete;
    Guard& operator=(Guard&&) = delete;
};

} // namespace mint::logging（命名空间结束）

#define MINT_LOG_AT(level_value, message)                                                                              \
    do {                                                                                                               \
        if (::mint::logging::should_log(level_value)) {                                                                \
            ::mint::logging::log((level_value), __FILE__, __LINE__, __func__, (message));                              \
        }                                                                                                              \
    } while (false)

#define MINT_LOG_TRACE(message) MINT_LOG_AT(::mint::logging::Level::Trace, (message))
#define MINT_LOG_DEBUG(message) MINT_LOG_AT(::mint::logging::Level::Debug, (message))
#define MINT_LOG_INFO(message) MINT_LOG_AT(::mint::logging::Level::Info, (message))
#define MINT_LOG_WARN(message) MINT_LOG_AT(::mint::logging::Level::Warn, (message))
#define MINT_LOG_ERROR(message) MINT_LOG_AT(::mint::logging::Level::Error, (message))
#define MINT_LOG_CRITICAL(message) MINT_LOG_AT(::mint::logging::Level::Critical, (message))
