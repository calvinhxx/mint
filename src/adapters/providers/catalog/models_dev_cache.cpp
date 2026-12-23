#include "models_dev_cache.h"
#include "platform/paths.h"
#include "platform/publication.h"

#include <ctime>
#include <random>
#include <stdexcept>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mint::models_dev_cache {
namespace fs = std::filesystem;
namespace {
constexpr std::size_t max_bytes = 16 * 1024 * 1024;
constexpr unsigned lifetime_seconds = 24 * 60 * 60;

[[noreturn]] void failed() { throw std::runtime_error("Cannot access the Models.dev cache."); }

#ifdef _WIN32
using Handle = HANDLE;
const auto invalid = INVALID_HANDLE_VALUE;
bool close_file(Handle handle) { return CloseHandle(handle) != 0; }
#else
using Handle = int;
constexpr int invalid = -1;
bool close_file(Handle handle) { return ::close(handle) == 0; }
#endif

struct File {
    explicit File(Handle value) : handle(value) {}
    ~File() { if (handle != invalid) close_file(handle); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    Handle handle;
};

struct Temporary {
    fs::path path;
    bool owned = false;
    ~Temporary() {
        std::error_code ignored;
        if (owned) fs::remove(path, ignored);
    }
};
} // namespace（匿名命名空间）

fs::path default_path() {
    const auto home = platform::mint_home();
    if (!home || !home->is_absolute()) throw std::runtime_error("Set MINT_HOME to an absolute directory.");
    return home->lexically_normal() / "cache" / "models.dev.json";
}

std::optional<Snapshot> read(const fs::path& path) {
    // Inspect the opened file so concurrent replacement cannot mix two snapshots.
    // 通过已打开的文件核对时间和大小，避免并发替换时混用两个快照。
#ifdef _WIN32
    File file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file.handle == invalid) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return std::nullopt;
        failed();
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(file.handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(file.handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) ||
        info.nFileSizeHigh || info.nFileSizeLow > max_bytes) failed();
    const auto ticks = [](FILETIME time) {
        return (static_cast<ULONGLONG>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto modified = ticks(info.ftLastWriteTime);
    const bool fresh = modified <= ticks(now) && ticks(now) - modified < lifetime_seconds * 10000000ULL;
    const auto size = static_cast<std::size_t>(info.nFileSizeLow);
#else
    File file(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC));
    if (file.handle == invalid && errno == ENOENT) return std::nullopt;
    struct stat info{};
    if (file.handle == invalid || ::fstat(file.handle, &info) || !S_ISREG(info.st_mode) ||
        info.st_size < 0 || static_cast<std::size_t>(info.st_size) > max_bytes) failed();
    const auto age = std::difftime(std::time(nullptr), info.st_mtime);
    const bool fresh = age >= 0 && age < lifetime_seconds;
    const auto size = static_cast<std::size_t>(info.st_size);
#endif
    std::string body(size, '\0');
    for (std::size_t pos = 0; pos < size;) {
#ifdef _WIN32
        DWORD n = 0;
        if (!ReadFile(file.handle, body.data() + pos, static_cast<DWORD>(size - pos), &n, nullptr) || !n) failed();
#else
        const auto n = ::read(file.handle, body.data() + pos, size - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) failed();
#endif
        pos += static_cast<std::size_t>(n);
    }
    return Snapshot{std::move(body), fresh};
}

void write(const fs::path& path, std::string_view body) {
    if (body.size() > max_bytes) failed();
    std::error_code error;
    const auto parent = path.parent_path();
    fs::create_directories(parent, error);
    if (error || !fs::is_directory(fs::symlink_status(parent, error))) failed();
    const auto status = fs::symlink_status(path, error);
    if (status.type() != fs::file_type::not_found && !fs::is_regular_file(status)) failed();

    // Exclusive creation and same-directory rename keep failed writes out of the live cache.
    // 独占创建临时文件后在同目录中重命名，写入失败时保留原缓存。
    std::random_device random;
    Temporary temp{parent / (".models-" + std::to_string(random()) + "-" + std::to_string(random()) + ".tmp")};
#ifdef _WIN32
    File file(CreateFileW(temp.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
#else
    File file(::open(temp.path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
#endif
    if (file.handle == invalid) failed();
    temp.owned = true;
    while (!body.empty()) {
#ifdef _WIN32
        DWORD n = 0;
        if (!WriteFile(file.handle, body.data(), static_cast<DWORD>(body.size()), &n, nullptr) || !n) failed();
#else
        const auto n = ::write(file.handle, body.data(), body.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) failed();
#endif
        body.remove_prefix(static_cast<std::size_t>(n));
    }
#ifdef _WIN32
    if (!FlushFileBuffers(file.handle)) failed();
#else
    if (!platform::sync_descriptor(file.handle)) failed();
#endif
    if (!close_file(std::exchange(file.handle, invalid))) failed();
    fs::rename(temp.path, path, error);
    if (error) failed();
    temp.owned = false;
}

} // namespace mint::models_dev_cache（命名空间结束）
