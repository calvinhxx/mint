#ifdef __linux__

#include "workspace/process.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <stdexcept>
#include <string>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace mint {
namespace {

// Fallback Landlock constants for older Linux UAPI headers running on newer kernels.
// 兼容旧版 Linux UAPI 头文件与较新内核的 Landlock 常量兜底定义。
#ifndef LANDLOCK_CREATE_RULESET_VERSION
#define LANDLOCK_CREATE_RULESET_VERSION (1U << 0)
#endif
#ifndef LANDLOCK_ACCESS_FS_EXECUTE
#define LANDLOCK_ACCESS_FS_EXECUTE (1ULL << 0)
#endif
#ifndef LANDLOCK_ACCESS_FS_WRITE_FILE
#define LANDLOCK_ACCESS_FS_WRITE_FILE (1ULL << 1)
#endif
#ifndef LANDLOCK_ACCESS_FS_READ_FILE
#define LANDLOCK_ACCESS_FS_READ_FILE (1ULL << 2)
#endif
#ifndef LANDLOCK_ACCESS_FS_READ_DIR
#define LANDLOCK_ACCESS_FS_READ_DIR (1ULL << 3)
#endif
#ifndef LANDLOCK_ACCESS_FS_REMOVE_DIR
#define LANDLOCK_ACCESS_FS_REMOVE_DIR (1ULL << 4)
#endif
#ifndef LANDLOCK_ACCESS_FS_REMOVE_FILE
#define LANDLOCK_ACCESS_FS_REMOVE_FILE (1ULL << 5)
#endif
#ifndef LANDLOCK_ACCESS_FS_MAKE_CHAR
#define LANDLOCK_ACCESS_FS_MAKE_CHAR (1ULL << 6)
#endif
#ifndef LANDLOCK_ACCESS_FS_MAKE_DIR
#define LANDLOCK_ACCESS_FS_MAKE_DIR (1ULL << 7)
#endif
#ifndef LANDLOCK_ACCESS_FS_MAKE_REG
#define LANDLOCK_ACCESS_FS_MAKE_REG (1ULL << 8)
#endif
#ifndef LANDLOCK_ACCESS_FS_MAKE_SOCK
#define LANDLOCK_ACCESS_FS_MAKE_SOCK (1ULL << 9)
#endif
#ifndef LANDLOCK_ACCESS_FS_MAKE_FIFO
#define LANDLOCK_ACCESS_FS_MAKE_FIFO (1ULL << 10)
#endif
#ifndef LANDLOCK_ACCESS_FS_MAKE_BLOCK
#define LANDLOCK_ACCESS_FS_MAKE_BLOCK (1ULL << 11)
#endif
#ifndef LANDLOCK_ACCESS_FS_MAKE_SYM
#define LANDLOCK_ACCESS_FS_MAKE_SYM (1ULL << 12)
#endif
#ifndef LANDLOCK_ACCESS_FS_REFER
#define LANDLOCK_ACCESS_FS_REFER (1ULL << 13)
#endif
#ifndef LANDLOCK_ACCESS_FS_TRUNCATE
#define LANDLOCK_ACCESS_FS_TRUNCATE (1ULL << 14)
#endif
#ifndef LANDLOCK_ACCESS_NET_BIND_TCP
#define LANDLOCK_ACCESS_NET_BIND_TCP (1ULL << 0)
#endif
#ifndef LANDLOCK_ACCESS_NET_CONNECT_TCP
#define LANDLOCK_ACCESS_NET_CONNECT_TCP (1ULL << 1)
#endif
#ifndef LANDLOCK_RULE_PATH_BENEATH
#define LANDLOCK_RULE_PATH_BENEATH 1
#endif
#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#endif
#ifndef SYS_landlock_add_rule
#define SYS_landlock_add_rule 445
#endif
#ifndef SYS_landlock_restrict_self
#define SYS_landlock_restrict_self 446
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

struct MintLandlockRulesetAttr {
    std::uint64_t handled_access_fs = 0;
    std::uint64_t handled_access_net = 0;
};

struct __attribute__((packed)) MintLandlockPathBeneathAttr {
    std::uint64_t allowed_access = 0;
    std::int32_t parent_fd = -1;
};

struct FdGuard {
    int fd = -1;
    explicit FdGuard(int value = -1) noexcept : fd(value) {}
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
    ~FdGuard() {
        if (fd >= 0) ::close(fd);
    }
};

#if defined(__x86_64__)
constexpr std::uint32_t kExpectedArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr std::uint32_t kExpectedArch = AUDIT_ARCH_AARCH64;
#endif

#if defined(__x86_64__) || defined(__aarch64__)
constexpr std::uint32_t kArg0LoOffset =
    static_cast<std::uint32_t>(offsetof(struct seccomp_data, args[0]))
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    + 4u
#endif
    ;
#endif

int probe_landlock_abi() noexcept {
    static const int cached = []() noexcept -> int {
#if !defined(__x86_64__) && !defined(__aarch64__)
        return 0;
#else
        const long version = ::syscall(SYS_landlock_create_ruleset, nullptr, 0,
                                       LANDLOCK_CREATE_RULESET_VERSION);
        return version >= 1 ? static_cast<int>(version) : 0;
#endif
    }();
    return cached;
}

std::uint64_t supported_fs_rights(int abi) noexcept {
    std::uint64_t rights =
        LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE |
        LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
        LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR |
        LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
        LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
        LANDLOCK_ACCESS_FS_MAKE_SYM;
    if (abi >= 2) rights |= LANDLOCK_ACCESS_FS_REFER;
    if (abi >= 3) rights |= LANDLOCK_ACCESS_FS_TRUNCATE;
    return rights;
}

bool add_path_rule(int ruleset_fd, int target_fd, std::uint64_t allowed) noexcept {
    MintLandlockPathBeneathAttr rule{};
    rule.allowed_access = allowed;
    rule.parent_fd = target_fd;
    return ::syscall(SYS_landlock_add_rule, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) == 0;
}

bool add_path_rule_by_name(int ruleset_fd, const char* path, std::uint64_t allowed,
                           bool optional = false) noexcept {
    const int fd = ::open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) {
        if (optional && (errno == ENOENT || errno == ENXIO || errno == EACCES || errno == EPERM))
            return true;
        return false;
    }
    const bool ok = add_path_rule(ruleset_fd, fd, allowed);
    const int saved_errno = errno;
    ::close(fd);
    if (!ok && optional && (saved_errno == EINVAL || saved_errno == ENXIO || saved_errno == EACCES))
        return true;
    return ok;
}

// Parse a positive decimal descriptor name without calling heap-allocating libc APIs.
// 在不触发堆分配的前提下解析十进制文件描述符名称。
int parse_fd_name(const char* name) noexcept {
    if (!name || !name[0] || name[0] == '.') return -1;
    std::uint64_t value = 0;
    for (const char* p = name; *p; ++p) {
        if (*p < '0' || *p > '9') return -1;
        value = value * 10u + static_cast<unsigned>(*p - '0');
        if (value > 0x7fffffffULL) return -1;
    }
    return static_cast<int>(value);
}

// Close all inherited descriptors >= 3 using async-signal-safe syscalls only.
// 仅使用异步信号安全的系统调用关闭所有编号 >= 3 的继承文件描述符。
void close_extra_fds(int max_fd) noexcept {
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;

    const int dir_fd = ::open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd >= 0) {
        char buf[4096];
        int pending[256];
        for (;;) {
            if (::lseek(dir_fd, 0, SEEK_SET) < 0) break;
            std::size_t count = 0;
            bool saw_more = false;
            for (;;) {
                const long nread = ::syscall(SYS_getdents64, dir_fd, buf, sizeof(buf));
                if (nread <= 0) break;
                for (long pos = 0; pos < nread;) {
                    unsigned short reclen = 0;
                    std::memcpy(&reclen, buf + pos + 16, sizeof(reclen));
                    if (reclen == 0) break;
                    const char* name = buf + pos + 19;
                    const int fd = parse_fd_name(name);
                    if (fd >= 3 && fd != dir_fd) {
                        if (count < 256) pending[count++] = fd;
                        else saw_more = true;
                    }
                    pos += reclen;
                }
            }
            if (count == 0) break;
            for (std::size_t i = 0; i < count; ++i) ::close(pending[i]);
            if (!saw_more) break;
        }
        ::close(dir_fd);
        return;
    }

    for (int fd = 3; fd < max_fd; ++fd) ::close(fd);
}

int dup_above_stdio(int fd) noexcept {
    if (fd < 0) return -1;
    int next = -1;
    do {
        next = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
    } while (next < 0 && errno == EINTR);
    return next;
}

int open_devnull_above_stdio() noexcept {
    int fd = -1;
    do {
        fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return -1;
    if (fd >= 3) return fd;
    const int relocated = dup_above_stdio(fd);
    ::close(fd);
    return relocated;
}

bool dup2_retry(int src, int dst) noexcept {
    while (::dup2(src, dst) < 0) {
        if (errno != EINTR) return false;
    }
    return true;
}

bool apply_landlock(int abi, int safe_root_fd, const char* scratch_path, ShellSandbox sandbox) noexcept {
    const std::uint64_t handled_fs = supported_fs_rights(abi);
    MintLandlockRulesetAttr attr{};
    attr.handled_access_fs = handled_fs;
    const bool restrict_net = abi >= 4;
    if (restrict_net) attr.handled_access_net = LANDLOCK_ACCESS_NET_BIND_TCP | LANDLOCK_ACCESS_NET_CONNECT_TCP;

    const std::size_t attr_size = restrict_net ? sizeof(MintLandlockRulesetAttr) : sizeof(std::uint64_t);
    const long ruleset_raw = ::syscall(SYS_landlock_create_ruleset, &attr, attr_size, 0);
    if (ruleset_raw < 0) return false;
    const int ruleset_fd = static_cast<int>(ruleset_raw);

    const std::uint64_t ro_rights =
        (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_EXECUTE) & handled_fs;
    // Allow normal file creation/renaming in writable dirs while denying char/block device creation.
    // 允许可写目录中的常规文件创建与重命名，但禁止创建字符或块设备节点。
    const std::uint64_t dir_rw_rights =
        (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_EXECUTE |
         LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
         LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
         LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_SYM |
         (abi >= 2 ? LANDLOCK_ACCESS_FS_REFER : 0ULL) |
         (abi >= 3 ? LANDLOCK_ACCESS_FS_TRUNCATE : 0ULL)) & handled_fs;
    // Non-directory rules must omit directory/create/remove rights or Landlock returns EINVAL.
    // 非目录文件规则不得包含目录或创建/删除权限，否则 Landlock 会返回 EINVAL。
    const std::uint64_t devnull_rights =
        (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE |
         (abi >= 3 ? LANDLOCK_ACCESS_FS_TRUNCATE : 0ULL)) & handled_fs;
    const std::uint64_t tty_rights =
        (LANDLOCK_ACCESS_FS_WRITE_FILE | (abi >= 3 ? LANDLOCK_ACCESS_FS_TRUNCATE : 0ULL)) & handled_fs;

    bool ok = add_path_rule_by_name(ruleset_fd, "/", ro_rights) &&
              add_path_rule_by_name(ruleset_fd, scratch_path, dir_rw_rights) &&
              add_path_rule_by_name(ruleset_fd, "/dev/null", devnull_rights) &&
              add_path_rule_by_name(ruleset_fd, "/dev/tty", tty_rights, true);
    if (ok && sandbox == ShellSandbox::WorkspaceWrite) {
        ok = add_path_rule(ruleset_fd, safe_root_fd, dir_rw_rights);
    }
    if (ok) {
        ok = ::syscall(SYS_landlock_restrict_self, ruleset_fd, 0) == 0;
    }
    ::close(ruleset_fd);
    return ok;
}

} // namespace（匿名命名空间）

bool landlock_available() noexcept {
    return probe_landlock_abi() >= 1 && ::prctl(PR_GET_SECCOMP) >= 0;
}

int spawn_landlock_child(int dir_fd, const std::filesystem::path& root,
                         const std::filesystem::path& scratch_dir,
                         const std::string& command, const std::vector<std::string>& env,
                         int out_fd, int in_fd, ShellSandbox sandbox) {
#if !defined(__x86_64__) && !defined(__aarch64__)
    (void)dir_fd;
    (void)root;
    (void)scratch_dir;
    (void)command;
    (void)env;
    (void)out_fd;
    (void)in_fd;
    (void)sandbox;
    throw std::runtime_error("Landlock sandbox is unavailable on this architecture.");
#else
    const int abi = probe_landlock_abi();
    if (abi < 1 || ::prctl(PR_GET_SECCOMP) < 0)
        throw std::runtime_error("Landlock + seccomp sandbox is unavailable.");
    if (dir_fd < 0 || out_fd < 0 || scratch_dir.empty())
        throw std::invalid_argument("Invalid sandbox launch arguments.");

    // Pin the workspace root before fork() so Landlock enforces the real root even when cwd is a subdir.
    // 在 fork() 前固定工作区根目录句柄，确保在子目录运行命令时 Landlock 仍以根目录授权。
    FdGuard root_fd(::open(root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (root_fd.fd < 0)
        throw std::runtime_error("Cannot open workspace root for sandbox.");

    // Pre-allocate all strings, argv/envp arrays, and BPF filter before fork().
    // 在 fork() 之前准备好所有字符串、参数数组、环境变量数组和 BPF 过滤程序。
    const std::string scratch_str = scratch_dir.native();
    std::vector<const char*> envp;
    envp.reserve(env.size() + 1);
    for (const auto& entry : env) envp.push_back(entry.c_str());
    envp.push_back(nullptr);

    const char* argv[] = {"/bin/sh", "-c", "--", command.c_str(), nullptr};
    const long open_max_raw = ::sysconf(_SC_OPEN_MAX);
    const int max_fd = static_cast<int>(std::clamp<long>(open_max_raw > 0 ? open_max_raw : 1024, 64, 65536));

    // Reject foreign syscall ABIs, x32 syscalls (on x86_64), and AF_INET/AF_INET6 socket() calls.
    // 拒绝异构架构系统调用表、x32 调用（x86_64）以及 IPv4/IPv6 socket() 创建。
    constexpr std::uint32_t kDenyEacces = SECCOMP_RET_ERRNO | (static_cast<std::uint32_t>(EACCES) & SECCOMP_RET_DATA);
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, static_cast<std::uint32_t>(offsetof(struct seccomp_data, arch))),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kExpectedArch, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, static_cast<std::uint32_t>(offsetof(struct seccomp_data, nr))),
#ifdef __x86_64__
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 4, 0),
#endif
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(SYS_socket), 0, 4),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, kArg0LoOffset),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(AF_INET), 1, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(AF_INET6), 0, 1),
        BPF_STMT(BPF_RET | BPF_K, kDenyEacces),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog{};
    prog.len = static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0]));
    prog.filter = filter;

    const pid_t pid = ::fork();
    if (pid < 0)
        throw std::runtime_error("Cannot start sandboxed command in the workspace.");
    if (pid == 0) {
        // Child executes async-signal-safe syscalls only and fails closed with exit 126.
        // 子进程仅执行异步信号安全系统调用，任何沙箱配置失败都以 126 退出（故障闭锁）。
        if (::setsid() < 0) ::_exit(126);
        if (::fchdir(dir_fd) < 0) ::_exit(126);

        const int safe_root_fd = dup_above_stdio(root_fd.fd);
        const int safe_out_fd = dup_above_stdio(out_fd);
        const int safe_in_fd = in_fd >= 0 ? dup_above_stdio(in_fd) : open_devnull_above_stdio();
        if (safe_root_fd < 0 || safe_out_fd < 0 || safe_in_fd < 0) ::_exit(126);

        if (!dup2_retry(safe_in_fd, STDIN_FILENO) ||
            !dup2_retry(safe_out_fd, STDOUT_FILENO) ||
            !dup2_retry(safe_out_fd, STDERR_FILENO)) {
            ::_exit(126);
        }

        if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) ::_exit(126);
        if (!apply_landlock(abi, safe_root_fd, scratch_str.c_str(), sandbox)) ::_exit(126);

        close_extra_fds(max_fd);

        if (::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) ::_exit(126);

        ::execve("/bin/sh", const_cast<char* const*>(argv), const_cast<char* const*>(envp.data()));
        ::_exit(127);
    }
    return static_cast<int>(pid);
#endif
}

} // namespace mint（命名空间结束）

#endif // __linux__
