#include "session_file.h"
#include "platform/publication.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/statfs.h>
#endif
#include <unistd.h>
#endif

namespace mint::session_file {
namespace fs = std::filesystem;
namespace {

#ifdef _WIN32
using Handle = HANDLE;
const auto invalid = INVALID_HANDLE_VALUE;
bool close_file(Handle handle) { return CloseHandle(handle) != 0; }

bool regular(DWORD attributes) {
    return attributes != INVALID_FILE_ATTRIBUTES &&
           !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE));
}

bool regular_file(Handle handle) {
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileType(handle) == FILE_TYPE_DISK && GetFileInformationByHandle(handle, &info)
           && regular(info.dwFileAttributes);
}
#else
using Handle = int;
constexpr int invalid = -1;
bool close_file(Handle handle) { return ::close(handle) == 0; }

bool regular_file(Handle handle) {
    struct stat info{};
    return ::fstat(handle, &info) == 0 && S_ISREG(info.st_mode) &&
           info.st_uid == ::geteuid() && !(info.st_mode & 0077);
}
#endif

struct File {
    explicit File(Handle value) : handle(value) {}
    ~File() { if (handle != invalid) close_file(handle); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    Handle release() { return std::exchange(handle, invalid); }
    Handle handle;
};

// Only remove a temporary file after this process has created it exclusively.
// 只有在当前进程独占创建临时文件后，才允许清理它。
struct Temporary {
    fs::path path;
#ifndef _WIN32
    int directory;
#endif
    bool owned = false;
#ifndef _WIN32
    struct stat created{};
    bool matches() const noexcept {
        struct stat entry{};
        return ::fstatat(directory, path.c_str(), &entry, AT_SYMLINK_NOFOLLOW) == 0 &&
               entry.st_dev == created.st_dev && entry.st_ino == created.st_ino;
    }
    void discard_name() noexcept {
        if (owned && matches() && ::unlinkat(directory, path.c_str(), 0) == 0) owned = false;
    }
#endif
    ~Temporary() {
        if (!owned) return;
#ifdef _WIN32
        DeleteFileW(path.c_str());
#else
        discard_name();
#endif
    }
};

} // namespace（匿名命名空间）

void ensure_directory(const fs::path& directory, bool create) {
    // A trailing separator would make lstat follow a directory symlink.
    // 末尾的分隔符会让 lstat 跟随目录符号链接。
    const auto path = directory.has_filename() ? directory : directory.parent_path();
#ifdef _WIN32
    if (create && CreateDirectoryW(path.c_str(), nullptr)) return;
    const auto attributes = GetFileAttributesW(path.c_str());
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return;
#else
    if (create && ::mkdir(path.c_str(), 0700) == 0) {
        File parent(::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (parent.handle == invalid || !platform::sync_descriptor(parent.handle))
            throw std::runtime_error("Cannot sync new session directory.");
        return;
    }
    struct stat info{};
    if (::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
        if (info.st_uid != ::geteuid() || (info.st_mode & 0022)) {
            std::string message = "Use a session directory owned by you and writable only by you.";
#ifdef __linux__
            // Detect WSL2 DrvFS (9P) mounts where POSIX mode bits cannot be restricted without metadata.
            // 检测 WSL2 DrvFS (9P) 挂载点，未启用 metadata 时无法收紧 POSIX 权限位。
            if (info.st_mode & 0022) {
                struct statfs fs_info{};
                constexpr decltype(fs_info.f_type) v9fs_magic = 0x01021997;
                if (::statfs(path.c_str(), &fs_info) == 0 && fs_info.f_type == v9fs_magic)
                    message += " On WSL2, move MINT_HOME to a Linux directory such as ~/.mint or mount DrvFS with metadata.";
            }
#endif
            throw std::runtime_error(message);
        }
        return;
    }
#endif
    throw std::runtime_error("Cannot access session directory");
}

// Keep the lock file in place so competing writers always lock the same file.
// 保留锁文件，确保并发写入者始终锁定同一个文件。
Lock::Lock(const fs::path& directory, const fs::path& leaf, std::string_view conflict) {
    const auto path = directory / leaf;
    // Retry short publication conflicts only. A live writer must still block recovery.
    // 仅对短暂的发布锁冲突进行重试。仍在写入的进程必须阻止恢复。
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (attempt) std::this_thread::sleep_for(std::chrono::milliseconds(6 * attempt));
#ifdef _WIN32
        File file(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (file.handle == invalid && GetLastError() == ERROR_SHARING_VIOLATION) {
            if (!conflict.empty()) throw std::runtime_error(std::string(conflict));
            continue;
        }
        if (file.handle == invalid || !regular_file(file.handle)) break;
#else
        File file(::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC, 0600));
        if (file.handle == invalid && errno == EINTR) continue;
        if (file.handle == invalid || !regular_file(file.handle)) break;
        if (::flock(file.handle, LOCK_EX | LOCK_NB) != 0) {
            if (errno == EINTR) continue;
            if (errno == EWOULDBLOCK) {
                if (!conflict.empty()) throw std::runtime_error(std::string(conflict));
                continue;
            }
            break;
        }
#endif
        handle_ = file.release();
        return;
    }
    throw std::runtime_error("Session store is busy or cannot be locked");
}

Lock::~Lock() { close_file(handle_); }

// Pin the file identity from the validated read until cleanup under the same session lock.
// 在同一会话锁内，从校验读取到清理都持有原始文件句柄。
struct Source {
#ifdef _WIN32
    FILE_ID_INFO id{};
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO standard{};
#else
    struct stat initial{};
#endif
    Handle pinned = invalid;
    ~Source() { if (pinned != invalid) close_file(pinned); }
};

bool unchanged(const fs::path& path, const ReadReceipt& receipt) noexcept {
    if (!receipt) return false;
#ifdef _WIN32
    File file(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file.handle == invalid || !regular_file(file.handle)) return false;
    FILE_ID_INFO id{};
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO standard{};
    if (!GetFileInformationByHandleEx(file.handle, FileIdInfo, &id, sizeof(id)) ||
        !GetFileInformationByHandleEx(file.handle, FileBasicInfo, &basic, sizeof(basic)) ||
        !GetFileInformationByHandleEx(file.handle, FileStandardInfo, &standard, sizeof(standard)))
        return false;
    return receipt->id.VolumeSerialNumber == id.VolumeSerialNumber &&
           std::memcmp(&receipt->id.FileId, &id.FileId, sizeof(id.FileId)) == 0 &&
           receipt->standard.EndOfFile.QuadPart == standard.EndOfFile.QuadPart &&
           receipt->basic.ChangeTime.QuadPart == basic.ChangeTime.QuadPart &&
           receipt->basic.LastWriteTime.QuadPart == basic.LastWriteTime.QuadPart &&
           standard.NumberOfLinks == 1;
#else
    struct stat current{};
    if (::lstat(path.c_str(), &current) != 0) return false;
    const auto& before = receipt->initial;
    if (before.st_dev != current.st_dev || before.st_ino != current.st_ino ||
        before.st_size != current.st_size || current.st_nlink != 1) return false;
#ifdef __APPLE__
    const auto c = current.st_ctimespec, b = before.st_ctimespec;
#else
    const auto c = current.st_ctim, b = before.st_ctim;
#endif
    return c.tv_sec == b.tv_sec && c.tv_nsec == b.tv_nsec;
#endif
}

std::string read(const fs::path& path, std::size_t max_bytes, ReadReceipt* receipt) {
    if (receipt) receipt->reset();
#ifdef _WIN32
    File file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
#else
    File file(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC));
#endif
    if (file.handle == invalid || !regular_file(file.handle))
        throw std::runtime_error("Cannot open regular session file");

    if (receipt) {
        auto source = std::make_shared<Source>();
#ifdef _WIN32
        HANDLE duplicated = invalid;
        if (GetFileInformationByHandleEx(file.handle, FileIdInfo, &source->id, sizeof(source->id)) &&
            GetFileInformationByHandleEx(file.handle, FileBasicInfo, &source->basic, sizeof(source->basic)) &&
            GetFileInformationByHandleEx(file.handle, FileStandardInfo, &source->standard, sizeof(source->standard)) &&
            DuplicateHandle(GetCurrentProcess(), file.handle, GetCurrentProcess(), &duplicated,
                            0, FALSE, DUPLICATE_SAME_ACCESS)) {
            source->pinned = duplicated;
            *receipt = std::move(source);
        }
#else
        if (::fstat(file.handle, &source->initial) == 0) {
            source->pinned = ::fcntl(file.handle, F_DUPFD_CLOEXEC, 0);
            if (source->pinned != invalid) *receipt = std::move(source);
        }
#endif
    }
    std::string data;
    char buffer[16384];
    for (;;) {
#ifdef _WIN32
        DWORD n = 0;
        if (!ReadFile(file.handle, buffer, sizeof(buffer), &n, nullptr))
            throw std::runtime_error("Cannot read session file");
#else
        const auto n = ::read(file.handle, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw std::runtime_error("Cannot read session file");
#endif
        if (!n) return data;
        const auto bytes = static_cast<std::size_t>(n);
        if (bytes > max_bytes - data.size()) throw std::runtime_error("Session file is too large");
        data.append(buffer, bytes);
    }
}

void replace(const fs::path& path, std::string_view data, bool create_only) {
    std::random_device random;
    const auto name = ".mint-" + std::to_string(random()) + "-" + std::to_string(random()) + ".tmp";
#ifdef _WIN32
    Temporary temp{path.parent_path() / name};
    File file(CreateFileW(temp.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                          FILE_ATTRIBUTE_NORMAL, nullptr));
#else
    File directory(::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (directory.handle == invalid) throw std::runtime_error("Cannot open session directory.");
    Temporary temp{name, directory.handle};
    File file(::openat(directory.handle, temp.path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (file.handle != invalid) {
        while (::fstat(file.handle, &temp.created) != 0)
            if (errno != EINTR) throw std::runtime_error("Cannot identify temporary session file");
    }
#endif
    if (file.handle == invalid) throw std::runtime_error("Cannot create temporary session file");
    temp.owned = true;
    while (!data.empty()) {
        const auto bytes = std::min<std::size_t>(data.size(), 65536);
#ifdef _WIN32
        DWORD n = 0;
        if (!WriteFile(file.handle, data.data(), static_cast<DWORD>(bytes), &n, nullptr) || !n)
            throw std::runtime_error("Cannot write session file");
#else
        const auto n = ::write(file.handle, data.data(), bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("Cannot write session file");
#endif
        data.remove_prefix(static_cast<std::size_t>(n));
    }
#ifdef _WIN32
    if (!FlushFileBuffers(file.handle) || !close_file(file.release()))
        throw std::runtime_error("Cannot finish session file");
    if (!create_only && !regular(GetFileAttributesW(path.c_str())))
        throw std::runtime_error("Cannot replace non-regular session file");
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (create_only ? 0 : MOVEFILE_REPLACE_EXISTING);
    if (!MoveFileExW(temp.path.c_str(), path.c_str(), flags))
        throw std::runtime_error("Cannot publish session file");
    temp.owned = false;
#else
    if (!platform::sync_descriptor(file.handle) || !close_file(file.release()) || !temp.matches())
        throw std::runtime_error("Cannot finish session file");
    const auto target = path.filename();
    if (create_only) {
        const auto result = platform::publish_exclusive(directory.handle, temp.path.c_str(), target.c_str());
        if (result == platform::Publication::Failed) throw std::runtime_error("Cannot create session file");
        temp.owned = result == platform::Publication::Linked;
        if (temp.owned) temp.discard_name();
    } else {
        struct stat info{};
        if (::fstatat(directory.handle, target.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(info.st_mode))
            throw std::runtime_error("Cannot replace non-regular session file");
        if (::renameat(directory.handle, temp.path.c_str(), directory.handle, target.c_str()) != 0)
            throw std::runtime_error("Cannot publish session file");
        temp.owned = false;
    }
    if (!platform::sync_descriptor(directory.handle) || temp.owned)
        throw PublishedError("Session file published but directory sync failed. Resume before continuing.");
#endif
}

} // namespace mint::session_file（命名空间结束）
