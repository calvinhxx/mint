#include "edit_file.h"
#include "files/paths.h"
#include "platform/publication.h"
#include "core/cancellation.h"

#include <cerrno>
#include <chrono>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <random>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>
#ifdef __linux__
#include <fstream>
#include <linux/magic.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#endif

namespace mint::edit_file {
namespace fs = std::filesystem;

struct Descriptor {
    int fd = -1;
    Descriptor() = default;
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    ~Descriptor() { if (fd >= 0) ::close(fd); }

    bool close() noexcept { return fd < 0 || ::close(std::exchange(fd, -1)) == 0; }

    void reset(int next) {
        if (next < 0) throw std::runtime_error("Cannot safely open edit path");
        if (fd >= 0) ::close(fd);
        fd = next;
    }
};

// Keep both inodes alive across approval, including if a path gets removed and reused.
// 审批期间持有目录与文件的句柄，避免路径被删除重建后复用原 inode。
struct Identity {
    fs::path relative;
    Descriptor parent;
    Descriptor source;
    struct stat original{};
    std::string birth_suffix;
    bool synced = true;
};

namespace {
constexpr std::size_t max_bytes = 4 * 1024 * 1024;

void open_parent(Descriptor& dir, const fs::path& root, const fs::path& relative) {
    if (relative.is_absolute() || !relative.has_filename() ||
        relative.native().find('\0') != std::string::npos || root.native().find('\0') != std::string::npos)
        throw std::runtime_error("Expected a workspace-relative file path");
    if (const auto leaf = relative.filename();
        leaf.native().front() == '.' && !workspace_detail::allowed_dot_component(workspace_detail::utf8(leaf), true))
        throw std::runtime_error("Expected a workspace-relative file path");
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    dir.reset(::open((root.has_filename() ? root : root.parent_path()).c_str(), flags));
    for (const auto& part : relative.parent_path()) {
        if (part == ".") continue;
        if (part.empty() || part == ".." ||
            (part.native().front() == '.' && !workspace_detail::allowed_dot_component(workspace_detail::utf8(part), false)))
            throw std::runtime_error("Parent and hidden paths are not allowed");
        dir.reset(::openat(dir.fd, part.c_str(), flags));
    }
}

struct stat status(int fd) {
    struct stat info{};
    if (::fstat(fd, &info) != 0) throw std::runtime_error("Cannot inspect edit path");
    return info;
}

bool same_file(const struct stat& a, const struct stat& b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

// Use the same fields in memory and after restart. Reading a file may change its access time.
// 内存检查和重启后的校验使用同一组字段。读取文件可能改变访问时间，因此排除该字段。
auto version_fields(auto& file) {
    return std::tie(file.st_dev, file.st_ino, file.st_nlink, file.st_size, file.st_mode, file.st_uid, file.st_gid,
#ifdef __APPLE__
                    file.st_ctimespec.tv_sec, file.st_ctimespec.tv_nsec,
                    file.st_mtimespec.tv_sec, file.st_mtimespec.tv_nsec,
                    file.st_birthtimespec.tv_sec, file.st_birthtimespec.tv_nsec);
#else
                    file.st_ctim.tv_sec, file.st_ctim.tv_nsec, file.st_mtim.tv_sec, file.st_mtim.tv_nsec);
#endif
}

bool matches(const struct stat& now, const struct stat& before) {
    return now.st_nlink == 1 && version_fields(now) == version_fields(before);
}

// Linux stat lacks birth time. Capture it through the held descriptor when the filesystem provides it.
// Linux 的 stat 不含创建时间。文件系统支持时，通过已持有的文件描述符获取该时间。
std::string birth_suffix([[maybe_unused]] int fd) {
#if defined(__linux__) && defined(STATX_BTIME) && defined(AT_EMPTY_PATH)
    struct statx info{};
    if (::statx(fd, "", AT_EMPTY_PATH, STATX_BTIME, &info) == 0 && (info.stx_mask & STATX_BTIME)) {
        const auto& birth = info.stx_btime;
        if (birth.tv_sec || birth.tv_nsec)
            return ":" + std::to_string(birth.tv_sec) + ":" + std::to_string(birth.tv_nsec);
    }
#endif
    return {};
}

std::string version_token(int dir, struct stat file, bool staged, std::string_view birth = {}) {
    // Rename and link change ctime. Only the staging token excludes it.
    // 重命名或建立链接会改变 ctime，只有暂存标识排除该字段。
    if (staged) {
#ifdef __APPLE__
        file.st_ctimespec = {};
#else
        file.st_ctim = {};
#endif
    }
    const auto parent = status(dir);
    std::string token = staged ? "staged-posix1:" : (birth.empty() ? "posix1:" : "posix2:");
    token += std::to_string(parent.st_dev) + ":" + std::to_string(parent.st_ino);
    std::apply([&](auto... fields) {
        ((token += ':', token += std::to_string(fields)), ...);
    }, version_fields(file));
    if (!staged) token += birth;
    return token;
}

bool unchanged(int dir, const char* name, const struct stat& before) {
    struct stat now{};
    return ::fstatat(dir, name, &now, AT_SYMLINK_NOFOLLOW) == 0 && matches(now, before);
}

void validate(const struct stat& info) {
    if (!S_ISREG(info.st_mode) || info.st_nlink != 1 || (info.st_mode & (S_ISUID | S_ISGID)))
        throw std::runtime_error("Expected a regular file without links or special permissions");
    if (!(info.st_mode & 0222)) throw std::runtime_error("Cannot edit a read-only file");
    if (info.st_size < 0 || static_cast<std::uintmax_t>(info.st_size) > max_bytes)
        throw std::runtime_error("File exceeds 4 MiB");
}

std::string contents(const Identity& id) {
    std::string bytes(static_cast<std::size_t>(id.original.st_size), '\0');
    for (std::size_t offset = 0; offset < bytes.size();) {
        const auto n = ::pread(id.source.fd, bytes.data() + offset, bytes.size() - offset,
                               static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("Cannot read edit target");
        offset += static_cast<std::size_t>(n);
    }
    return bytes;
}

struct Temporary {
    int dir;
    std::string name;
    Descriptor file;

    explicit Temporary(int parent) : dir(parent) {
        std::random_device random;
        name = ".mint-" + std::to_string(random()) + "-" + std::to_string(random()) + ".tmp";
        file.reset(::openat(dir, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    }
    ~Temporary() { discard_name(); }
    void discard_name() noexcept {
        // Never remove a different file placed at our temporary name.
        // 临时路径被替换时，不删除其他进程放在该位置的文件。
        struct stat held{}, entry{};
        if (!name.empty() && ::fstat(file.fd, &held) == 0 &&
            ::fstatat(dir, name.c_str(), &entry, AT_SYMLINK_NOFOLLOW) == 0 && same_file(held, entry) &&
            ::unlinkat(dir, name.c_str(), 0) == 0) name.clear();
    }
};

void publish_new(Temporary& temp, const char* name) {
    const auto result = platform::publish_exclusive(temp.dir, temp.name.c_str(), name);
    if (result == platform::Publication::Failed) throw std::runtime_error("Cannot create file without overwriting");
    if (result == platform::Publication::Renamed) temp.name.clear();
    else temp.discard_name();
}
} // namespace（匿名命名空间）

Snapshot read(const fs::path& root, const fs::path& relative, bool create) {
    auto id = std::make_shared<Identity>();
    id->relative = relative;
    open_parent(id->parent, root, relative);
    const auto name = relative.filename();
    struct stat entry{};
    if (::fstatat(id->parent.fd, name.c_str(), &entry, AT_SYMLINK_NOFOLLOW) != 0) {
        if (create && errno == ENOENT) return {{}, id};
        throw std::runtime_error("Cannot inspect edit target");
    }
    if (create) throw std::runtime_error("File already exists");
    validate(entry);
    // Verify write access, but only open the original for reading.
    // 检查写权限，但只以只读方式打开原文件。
    if (::faccessat(id->parent.fd, name.c_str(), W_OK, AT_EACCESS | AT_SYMLINK_NOFOLLOW) != 0)
        throw std::runtime_error("Cannot edit a read-only file");
    id->source.reset(::openat(id->parent.fd, name.c_str(),
                             O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC));
    id->original = status(id->source.fd);
    validate(id->original);
    if (!same_file(entry, id->original)) throw std::runtime_error("Edit target changed");
    id->birth_suffix = birth_suffix(id->source.fd);
    return {contents(*id), id};
}

bool synced(const std::shared_ptr<const Identity>& identity) {
    return identity && identity->synced;
}

bool same_target(const Snapshot& left, const Snapshot& right) {
    return left.identity && right.identity && left.identity->source.fd >= 0 && right.identity->source.fd >= 0 &&
           same_file(left.identity->original, right.identity->original);
}

bool same_name(const fs::path& left, const fs::path& right) {
    return left == right;
}

bool same_absence(const Snapshot& left, const Snapshot& right) {
    return left.identity && right.identity && left.identity->source.fd < 0 && right.identity->source.fd < 0 &&
           left.identity->relative == right.identity->relative &&
           same_file(status(left.identity->parent.fd), status(right.identity->parent.fd));
}

bool same_version(const Snapshot& left, const Snapshot& right) {
    return same_target(left, right) && left.identity->relative == right.identity->relative &&
           matches(left.identity->original, right.identity->original) &&
           same_file(status(left.identity->parent.fd), status(right.identity->parent.fd)) &&
           left.bytes == right.bytes;
}

std::string version(const std::shared_ptr<const Identity>& identity) {
    if (!identity || identity->source.fd < 0) return {};
    // Serialize the captured file metadata. A later edit must never become the saved version.
    // 序列化捕获时的文件元数据，避免把后续修改当作保存版本。
    return version_token(identity->parent.fd, identity->original, false, identity->birth_suffix);
}

bool matches_version(std::string_view recorded_version, const std::shared_ptr<const Identity>& current) {
    if (!current || current->source.fd < 0) return false;
    // Existing posix1 archives still require an exact match of every field they captured.
    // 旧版 posix1 存档仍须精确匹配当时记录的全部字段。
    if (recorded_version.starts_with("posix1:"))
        return recorded_version == version_token(current->parent.fd, current->original, false);
    return recorded_version == version(current);
}

bool matches_staged(std::string_view token, const std::shared_ptr<const Identity>& identity) {
    return !token.empty() && identity && identity->source.fd >= 0 &&
           token == version_token(identity->parent.fd, identity->original, true);
}

bool matches_edited(std::string_view recorded_version, const std::shared_ptr<const Identity>& current,
                    bool retained_identity) {
    if (!current || current->source.fd < 0) return false;
    const auto format = recorded_version.substr(0, recorded_version.find(':'));
    auto remaining = recorded_version.substr(format.size());
    if (format == "posix2") {
        if (current->birth_suffix.empty() || !remaining.ends_with(current->birth_suffix)) return false;
        remaining.remove_suffix(current->birth_suffix.size());
    } else if (format == "posix1") {
        // Without a pinned inode or a recorded birth time the inode number could have been reused.
        // 没有持续持有的文件句柄或已记录的创建时间时，文件的 inode 编号可能已被复用。
#ifdef __APPLE__
        const auto& birth = current->original.st_birthtimespec;
        const bool has_birth = birth.tv_sec || birth.tv_nsec;
#else
        constexpr bool has_birth = false;
#endif
        if (!retained_identity && !has_birth) return matches_version(recorded_version, current);
    } else return false;
    // Parse the same typed fields used by the writer. Require a complete, canonical full version.
    // 按写入时的类型和顺序解析各字段，只接受规范且完整的正式版本标识。
    const auto number = [&](auto& field) {
        if (!remaining.starts_with(':')) return false;
        remaining.remove_prefix(1);
        const auto [end, error] = std::from_chars(remaining.data(), remaining.data() + remaining.size(), field);
        if (error != std::errc{}) return false;
        const auto length = static_cast<std::size_t>(end - remaining.data());
        if (remaining.substr(0, length) != std::to_string(field)) return false;
        remaining.remove_prefix(length);
        return true;
    };
    struct stat parent{}, recorded{};
    if (!number(parent.st_dev) || !number(parent.st_ino) ||
        !std::apply([&](auto&... fields) { return (number(fields) && ...); }, version_fields(recorded)) ||
        !remaining.empty() || !same_file(parent, status(current->parent.fd))) return false;

    // Only size, change time and modification time may drift. Keep birth time when available.
    // 只允许大小、状态变更时间和修改时间变化。系统提供创建时间时仍须核对。
    if (recorded.st_size < 0 || static_cast<std::uintmax_t>(recorded.st_size) > max_bytes) return false;
    recorded.st_size = current->original.st_size;
    const auto accept_time = [](auto& stamp, const auto& live) {
        if (stamp.tv_nsec < 0 || stamp.tv_nsec >= 1000000000) return false;
        stamp = live;
        return true;
    };
#ifdef __APPLE__
    if (!accept_time(recorded.st_ctimespec, current->original.st_ctimespec) ||
        !accept_time(recorded.st_mtimespec, current->original.st_mtimespec)) return false;
#else
    if (!accept_time(recorded.st_ctim, current->original.st_ctim) ||
        !accept_time(recorded.st_mtim, current->original.st_mtim)) return false;
#endif
    return matches(current->original, recorded);
}

namespace {
#ifdef __linux__
// DrvFS without metadata synthesizes mode bits from Windows ACLs even after a successful fchmod.
// 未启用元数据的 DrvFS 即使成功执行 fchmod，也会根据 Windows ACL 合成权限位。
bool inherited_windows_mode(int fd, const struct stat& initial) {
    struct statfs mount{};
    if (::fstatfs(fd, &mount) != 0 || mount.f_type != V9FS_MAGIC) return false;
    const auto device = std::to_string(major(initial.st_dev)) + ":" + std::to_string(minor(initial.st_dev));
    std::ifstream mounts("/proc/self/mountinfo");
    std::string line;
    while (std::getline(mounts, line)) {
        const auto first = line.find(' ');
        if (first == line.npos) continue;
        const auto second = line.find(' ', first + 1);
        if (second == line.npos || !std::string_view(line).substr(second + 1).starts_with(device + " ")) continue;
        if (line.find(" - 9p ") != line.npos && line.find(",aname=drvfs;") != line.npos &&
            line.find("metadata") == line.npos) return true;
    }
    return false;
}

// Some 9p mounts hide a renamed file until all staging handles have closed.
// 部分 9p 挂载点在所有暂存句柄关闭之前无法访问重命名后的文件。
std::shared_ptr<const Identity> recover_9p_rename(
        Temporary& temp, Identity& held, const struct stat& staged,
        const fs::path& root, std::string_view replacement) noexcept {
    struct statfs mount{};
    if (::fstatfs(temp.dir, &mount) != 0 || mount.f_type != V9FS_MAGIC ||
        !temp.file.close() || !held.source.close() || !held.synced) return {};
    try {
        // Require the same parent, staged inode, metadata and bytes. Only ctime changes on rename.
        // 核对父目录、暂存文件的 inode、元数据和完整内容。重命名只允许 ctime 变化。
        const auto live = read(root, held.relative, false);
        if (live.bytes != replacement || live.identity->birth_suffix != held.birth_suffix ||
            !matches_staged(version_token(temp.dir, staged, true), live.identity) ||
            !unchanged(temp.dir, held.relative.filename().c_str(), live.identity->original)) return {};
        return live.identity;
    } catch (...) {
        // The rename already succeeded. Never turn a verification failure into a retryable edit.
        // 重命名已成功，不能将核验失败当作可以重试的编辑。
        return {};
    }
}
#endif

void lock_target(Descriptor& parent, const fs::path& root, const fs::path& relative, const Snapshot& expected) {
    if (!expected.identity || expected.identity->relative != relative)
        throw std::runtime_error("Edit path differs from the approved path");
    const auto& id = *expected.identity;
    open_parent(parent, root, relative);
    if (!same_file(status(parent.fd), status(id.parent.fd)))
        throw std::runtime_error("Parent directory changed after approval");
    // Serialize cooperating Mint writers without leaving a lock file in the project.
    // 用目录锁协调 Mint 写入，避免在项目中留下锁文件。
    for (int attempt = 0; ; ++attempt) {
        if (::flock(parent.fd, LOCK_EX | LOCK_NB) == 0) break;
        if (attempt == 3 || (errno != EINTR && errno != EWOULDBLOCK))
            throw std::runtime_error("Cannot lock the edit directory");
        std::this_thread::sleep_for(std::chrono::milliseconds(5 * (attempt + 1)));
    }
    if (id.source.fd >= 0 && !unchanged(parent.fd, relative.filename().c_str(), id.original))
        throw std::runtime_error("Edit target changed after approval");
}
} // namespace（匿名命名空间）

bool remove_created(const fs::path& root, const fs::path& relative, const Snapshot& expected,
                    const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    Descriptor parent, current;
    lock_target(parent, root, relative, expected);
    const auto& id = *expected.identity;
    const auto name = relative.filename();
    if (id.source.fd < 0 || contents(id) != expected.bytes)
        throw std::runtime_error("Created file changed after approval");
    check_cancelled(cancelled);
    open_parent(current, root, relative);
    if (!same_file(status(parent.fd), status(current.fd)) || !unchanged(parent.fd, name.c_str(), id.original))
        throw std::runtime_error("Created file changed after approval");
    if (::unlinkat(parent.fd, name.c_str(), 0) != 0) throw std::runtime_error("Cannot remove created file");
    return platform::sync_descriptor(parent.fd);
}

std::optional<unsigned> file_mode(const Snapshot& snapshot) noexcept {
    if (!snapshot.identity || snapshot.identity->source.fd < 0) return std::nullopt;
    return static_cast<unsigned>(snapshot.identity->original.st_mode & 0777u);
}

std::shared_ptr<const Identity> commit(const fs::path& root, const fs::path& relative, const Snapshot& expected,
                                       std::string_view replacement, const std::function<bool()>& cancelled,
                                       const std::function<void(std::string_view)>& prepare,
                                       std::optional<unsigned> create_mode) {
    check_cancelled(cancelled);
    if (replacement.size() > max_bytes) throw std::runtime_error("File exceeds 4 MiB");
    Descriptor parent;
    lock_target(parent, root, relative, expected);
    const auto& id = *expected.identity;
    const bool create = id.source.fd < 0;
    const auto name = relative.filename();
    auto published = std::make_shared<Identity>();
    published->relative = relative;

    Temporary temp(parent.fd);
#ifdef __linux__
    const auto initial = status(temp.file.fd);
#endif
    auto remaining = replacement;
    while (!remaining.empty()) {
        check_cancelled(cancelled);
        const auto n = ::write(temp.file.fd, remaining.data(), remaining.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("Cannot write temporary file");
        remaining.remove_prefix(static_cast<std::size_t>(n));
    }
    // A retained writer would prevent Linux from executing an edited script.
    // Linux 上保留可写句柄会阻止运行刚编辑过的脚本。
    published->source.reset(::openat(parent.fd, temp.name.c_str(),
                                      O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC));
    published->birth_suffix = birth_suffix(published->source.fd);
    auto mode = static_cast<mode_t>(create ? (create_mode ? (*create_mode & 0777u) : 0600u)
                                           : (id.original.st_mode & 0777));
    if (::fchmod(temp.file.fd, mode) != 0) throw std::runtime_error("Cannot set file permissions");
    if (!platform::sync_descriptor(temp.file.fd)) throw std::runtime_error("Cannot finish temporary file");
    const auto staged = status(temp.file.fd);
#ifdef __linux__
    // Only new project files can retain their original inherited mode. Never relax an existing file's mode.
    // 仅新建项目文件可保留初始继承的权限。已有文件仍须严格保持原权限。
    if (create && (staged.st_mode & 07777) != mode && initial.st_mode == staged.st_mode &&
        same_file(initial, staged) && inherited_windows_mode(temp.file.fd, initial))
        mode = initial.st_mode & 0777;
#endif
    if (!same_file(staged, status(published->source.fd)) || staged.st_nlink != 1 || (staged.st_mode & 07777) != mode)
        throw std::runtime_error("Temporary file changed");
    if (prepare) prepare(version_token(parent.fd, staged, true));

    // Reopen the approved path after staging and compare both identity and contents.
    // 临时文件写好后重新打开审批路径，复核文件身份与内容。
    check_cancelled(cancelled);
    if (!create && expected.bytes != contents(id))
        throw std::runtime_error("Edit target changed after approval");
    check_cancelled(cancelled);
    Descriptor current;
    open_parent(current, root, relative);
    if (!same_file(status(parent.fd), status(current.fd)) ||
        !unchanged(parent.fd, temp.name.c_str(), staged) ||
        (!create && !unchanged(parent.fd, name.c_str(), id.original)))
        throw std::runtime_error("Edit target changed after approval");
    if (create) {
        publish_new(temp, name.c_str());
    } else {
        if (::renameat(parent.fd, temp.name.c_str(), parent.fd, name.c_str()) != 0)
            throw std::runtime_error("Cannot replace edit target");
        temp.name.clear();
    }
    // Report a failed directory sync separately. The rename already took effect.
    // 目录同步失败时单独报告，此时重命名已经生效。
    published->synced = platform::sync_descriptor(parent.fd);
    if (!temp.name.empty()) return {};
    if (::fstat(temp.file.fd, &published->original) != 0) {
#ifdef __linux__
        if (errno == ENOENT) return recover_9p_rename(temp, *published, staged, root, replacement);
#endif
        return {};
    }
    if (!same_file(staged, published->original) || published->original.st_nlink != 1 ||
        (published->original.st_mode & 07777) != mode) return {};
    std::swap(published->parent.fd, current.fd);
    return published;
}

} // namespace mint::edit_file（命名空间结束）
