#include "platform/child_process.h"

#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <spawn.h>
#include <stdexcept>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace mint::platform {
namespace {

struct Spawn {
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};
    Spawn() {
        if (::posix_spawn_file_actions_init(&actions))
            throw std::runtime_error("Cannot prepare child streams.");
        if (::posix_spawnattr_init(&attributes)) {
            ::posix_spawn_file_actions_destroy(&actions);
            throw std::runtime_error("Cannot prepare child attributes.");
        }
    }
    ~Spawn() {
        ::posix_spawnattr_destroy(&attributes);
        ::posix_spawn_file_actions_destroy(&actions);
    }
};

void configure_fd_isolation(Spawn& config) {
    short flags = POSIX_SPAWN_SETSID;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#elif defined(MINT_HAS_SPAWN_CLOSEFROM)
    if (::posix_spawn_file_actions_addclosefrom_np(&config.actions, 3))
        throw std::runtime_error("Cannot close inherited descriptors for child.");
#else
    std::unique_ptr<DIR, int (*)(DIR*)> entries(nullptr, ::closedir);
    do {
        entries.reset(::opendir("/proc/self/fd"));
    } while (!entries && errno == EINTR);
    const int scan_fd = entries ? ::dirfd(entries.get()) : -1;
    if (scan_fd < 0) throw std::runtime_error("Cannot inspect inherited descriptors for child.");
    for (;;) {
        errno = 0;
        const auto* entry = ::readdir(entries.get());
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) throw std::runtime_error("Cannot inspect inherited descriptors for child.");
            break;
        }
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") continue;
        const auto end = name.data() + name.size();
        int fd = -1;
        const auto [ptr, error] = std::from_chars(name.data(), end, fd);
        if (error != std::errc{} || ptr != end || fd < 0)
            throw std::runtime_error("Invalid inherited descriptor.");
        if (fd > STDERR_FILENO && fd != scan_fd && ::posix_spawn_file_actions_addclose(&config.actions, fd))
            throw std::runtime_error("Cannot close inherited descriptors for child.");
    }
    if (::closedir(entries.release()))
        throw std::runtime_error("Cannot close descriptor directory for child.");
#endif
    if (::posix_spawnattr_setflags(&config.attributes, flags))
        throw std::runtime_error("Cannot isolate child process group.");
}

std::vector<char*> pointers(const std::vector<std::string>& strings) {
    std::vector<char*> result;
    result.reserve(strings.size() + 1);
    for (const auto& value : strings) result.push_back(const_cast<char*>(value.c_str()));
    result.push_back(nullptr);
    return result;
}

} // namespace（匿名命名空间）

std::vector<std::string> child_environment(std::initializer_list<const char*> keys,
                                           std::initializer_list<const char*> extra) {
    std::vector<std::string> variables;
    auto set_var = [&](const char* key) {
        const auto* value = std::getenv(key);
        if (!value) return;
        const std::string prefix = std::string(key) + '=';
        // Deduplicate keys so later lists override earlier entries cleanly.
        // 对环境变量键去重，确保后续列表可干净覆盖先前条目。
        for (auto& existing : variables) {
            if (existing.starts_with(prefix)) {
                existing = prefix + value;
                return;
            }
        }
        variables.push_back(prefix + value);
    };
    for (auto list : {keys, extra}) {
        for (const auto* key : list) set_var(key);
    }
    return variables;
}

std::vector<std::string> standard_child_environment(std::initializer_list<const char*> extra) {
    return child_environment({
        "PATH", "HOME", "TMPDIR", "TEMP", "TMP", "USER", "LANG", "LC_ALL",
        "VCPKG_ROOT", "SDKROOT", "DEVELOPER_DIR",
        "VIRTUAL_ENV", "CONDA_PREFIX", "PYTHONPATH", "NODE_ENV",
        "CARGO_HOME", "RUSTUP_HOME", "GOPATH", "GOBIN", "GOMODCACHE",
        "CC", "CXX", "PKG_CONFIG_PATH", "CMAKE_PREFIX_PATH", "JAVA_HOME",
        "HTTP_PROXY", "HTTPS_PROXY", "NO_PROXY", "http_proxy", "https_proxy", "no_proxy",
    }, extra);
}

int spawn_child(const std::vector<std::string>& argv, const std::vector<std::string>& environment,
                ChildIO io, const std::string& failure) {
    if (argv.empty() || argv.front().empty()) throw std::invalid_argument("Expected a child executable.");
    Spawn config;
    auto* actions = &config.actions;
    // Bind the original directory before redirecting streams and closing inherited descriptors.
    // 先绑定原始目录，再重定向标准流并关闭继承的描述符。
    if (io.directory >= 0 && ::posix_spawn_file_actions_addfchdir_np(actions, io.directory))
        throw std::runtime_error("Cannot set child working directory.");
    const int input = io.input >= 0 ? ::posix_spawn_file_actions_adddup2(actions, io.input, STDIN_FILENO)
                                    : ::posix_spawn_file_actions_addopen(actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    const int output = io.output >= 0 ? ::posix_spawn_file_actions_adddup2(actions, io.output, STDOUT_FILENO)
                                      : ::posix_spawn_file_actions_addopen(actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    if (input || output)
        throw std::runtime_error("Cannot redirect child input or output.");
    const int diagnostic_fd = io.merge_error ? STDOUT_FILENO : io.error;
    const int error = diagnostic_fd >= 0 ? ::posix_spawn_file_actions_adddup2(actions, diagnostic_fd, STDERR_FILENO)
                                        : ::posix_spawn_file_actions_addopen(actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (error) throw std::runtime_error("Cannot redirect child diagnostics.");
    configure_fd_isolation(config);

    const auto args = pointers(argv);
    const auto env = pointers(environment);
    pid_t pid = -1;
    if (::posix_spawnp(&pid, args.front(), actions, &config.attributes, args.data(), env.data()))
        throw std::runtime_error(failure);
    return pid;
}

void stop_child_group(int& pid) noexcept {
    if (pid <= 0) return;
    // Keep the leader waitable until the group is signalled to prevent PID reuse.
    // 向进程组发送信号后再回收组长，避免进程号被复用。
    ::kill(-pid, SIGKILL);
    while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    pid = -1;
}

} // namespace mint::platform（命名空间结束）
