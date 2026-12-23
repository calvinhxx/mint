#include "platform/publication.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mint::platform {

NewFileStatus write_new_file(const std::filesystem::path& path, std::string_view content) noexcept {
#ifdef _WIN32
    const HANDLE handle = ::CreateFileW(
        path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) return NewFileStatus::Exists;
        return NewFileStatus::Failed;
    }
    std::size_t written = 0;
    bool ok = true;
    while (written < content.size()) {
        const auto chunk = static_cast<DWORD>(
            content.size() - written > static_cast<std::size_t>(MAXDWORD)
                ? MAXDWORD
                : content.size() - written);
        DWORD count = 0;
        if (!::WriteFile(handle, content.data() + written, chunk, &count, nullptr) || count == 0) {
            ok = false;
            break;
        }
        written += count;
    }
    if (ok && !::FlushFileBuffers(handle)) ok = false;
    ::CloseHandle(handle);
    if (!ok) {
        ::DeleteFileW(path.c_str());
        return NewFileStatus::Failed;
    }
    return NewFileStatus::Created;
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST || errno == ELOOP) return NewFileStatus::Exists;
        return NewFileStatus::Failed;
    }
    std::size_t written = 0;
    bool ok = true;
    while (written < content.size()) {
        const auto n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (n == 0) {
            ok = false;
            break;
        }
        written += static_cast<std::size_t>(n);
    }
    if (ok && !sync_descriptor(fd)) ok = false;
    const int close_rc = ::close(fd);
    if (!ok || close_rc != 0) {
        ::unlink(path.c_str());
        return NewFileStatus::Failed;
    }
    return NewFileStatus::Created;
#endif
}

ReadFileResult read_regular_file(const std::filesystem::path& path, std::size_t max_bytes) noexcept {
#ifdef _WIN32
    const HANDLE handle = ::CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return {ReadFileStatus::NotFound, {}};
        const DWORD attrs = ::GetFileAttributesW(path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES &&
            (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
            return {ReadFileStatus::NotRegular, {}};
        return {ReadFileStatus::Failed, {}};
    }
    struct HandleGuard {
        HANDLE handle;
        ~HandleGuard() { ::CloseHandle(handle); }
    } guard{handle};

    if (::GetFileType(handle) != FILE_TYPE_DISK) return {ReadFileStatus::NotRegular, {}};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(handle, &info)) return {ReadFileStatus::Failed, {}};
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        return {ReadFileStatus::NotRegular, {}};
    const std::uint64_t size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) |
                               static_cast<std::uint64_t>(info.nFileSizeLow);
    if (size > max_bytes) return {ReadFileStatus::TooLarge, {}};

    try {
        std::string content;
        content.reserve(static_cast<std::size_t>(size));
        char buffer[8192];
        for (;;) {
            DWORD count = 0;
            if (!::ReadFile(handle, buffer, static_cast<DWORD>(sizeof(buffer)), &count, nullptr))
                return {ReadFileStatus::Failed, {}};
            if (count == 0) break;
            if (content.size() > max_bytes || static_cast<std::size_t>(count) > max_bytes - content.size())
                return {ReadFileStatus::TooLarge, {}};
            content.append(buffer, count);
        }
        return {ReadFileStatus::Ok, std::move(content)};
    } catch (...) {
        return {ReadFileStatus::Failed, {}};
    }
#else
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        if (errno == ENOENT) return {ReadFileStatus::NotFound, {}};
        if (errno == ELOOP || errno == EISDIR) return {ReadFileStatus::NotRegular, {}};
        return {ReadFileStatus::Failed, {}};
    }
    struct FdGuard {
        int fd;
        ~FdGuard() { ::close(fd); }
    } guard{fd};

    struct stat st{};
    if (::fstat(fd, &st) != 0) return {ReadFileStatus::Failed, {}};
    if (!S_ISREG(st.st_mode)) return {ReadFileStatus::NotRegular, {}};
    if (st.st_size < 0 || static_cast<std::uintmax_t>(st.st_size) > max_bytes)
        return {ReadFileStatus::TooLarge, {}};

    try {
        std::string content;
        content.reserve(static_cast<std::size_t>(st.st_size));
        char buffer[8192];
        for (;;) {
            const auto n = ::read(fd, buffer, sizeof(buffer));
            if (n < 0) {
                if (errno == EINTR) continue;
                return {ReadFileStatus::Failed, {}};
            }
            if (n == 0) break;
            const auto chunk = static_cast<std::size_t>(n);
            // Enforce max_bytes per chunk to prevent size-growth races after fstat.
            // 按块校验 max_bytes，防止 fstat 后文件增长导致的竞态。
            if (content.size() > max_bytes || chunk > max_bytes - content.size())
                return {ReadFileStatus::TooLarge, {}};
            content.append(buffer, chunk);
        }
        return {ReadFileStatus::Ok, std::move(content)};
    } catch (...) {
        return {ReadFileStatus::Failed, {}};
    }
#endif
}

#ifndef _WIN32
bool sync_descriptor(int fd) noexcept {
    int rc;
    do {
        rc = ::fsync(fd);
    } while (rc < 0 && errno == EINTR);
    return rc == 0;
}

Publication publish_exclusive(int directory, const char* temporary, const char* target) noexcept {
    int error = ENOSYS;
#if defined(__APPLE__) && defined(RENAME_EXCL)
    error = ::renameatx_np(directory, temporary, directory, target, RENAME_EXCL) == 0 ? 0 : errno;
#elif defined(__linux__) && defined(RENAME_NOREPLACE)
    error = ::renameat2(directory, temporary, directory, target, RENAME_NOREPLACE) == 0 ? 0 : errno;
#endif
    if (!error) return Publication::Renamed;
    if (error != ENOSYS && error != EINVAL && error != ENOTSUP && error != EOPNOTSUPP)
        return Publication::Failed;
    return ::linkat(directory, temporary, directory, target, 0) == 0 ? Publication::Linked : Publication::Failed;
}
#endif

} // namespace mint::platform（命名空间结束）
