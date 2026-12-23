#include "shell_process.h"
#include "spill_store.h"
#include "core/cancellation.h"
#include "platform/child_process.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace mint {
namespace {
using platform::Pipe;
constexpr std::size_t output_half = 4096;
constexpr auto spill_limit = SpillStore::max_spill_bytes;
constexpr std::size_t background_output_limit = 256 * 1024;

struct Child {
    int pid;
    ~Child() { stop(); }
    void stop() { platform::stop_child_group(pid); }
};

struct SandboxScratch {
    std::filesystem::path dir;
    SandboxScratch() = default;
    SandboxScratch(const SandboxScratch&) = delete;
    SandboxScratch& operator=(const SandboxScratch&) = delete;
    SandboxScratch(SandboxScratch&& other) noexcept : dir(std::move(other.dir)) { other.dir.clear(); }
    SandboxScratch& operator=(SandboxScratch&& other) noexcept {
        if (this != &other) {
            cleanup();
            dir = std::move(other.dir);
            other.dir.clear();
        }
        return *this;
    }
    ~SandboxScratch() { cleanup(); }
    void cleanup() noexcept {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            dir.clear();
        }
    }
    std::filesystem::path release() noexcept { return std::exchange(dir, {}); }
};

#ifdef __APPLE__
std::string escape_sbpl(std::string_view path) {
    std::string escaped;
    escaped.reserve(path.size());
    for (const char ch : path) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || byte == 0x7f)
            throw std::runtime_error("Cannot build sandbox policy for working directory.");
        if (ch == '\\' || ch == '"') escaped.push_back('\\');
        escaped.push_back(ch);
    }
    return escaped;
}

SandboxScratch make_sandbox_scratch() {
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec || base.empty()) throw std::runtime_error("Cannot locate temporary directory for sandbox.");
    std::string pattern = (base / "mint-sb-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
        throw std::runtime_error("Cannot create temporary directory for sandbox.");
    SandboxScratch scratch;
    scratch.dir = std::filesystem::canonical(pattern, ec);
    if (ec) scratch.dir = pattern;
    return scratch;
}
#else
SandboxScratch make_sandbox_scratch() { return {}; }
#endif

#ifdef __linux__
const char* find_bwrap() noexcept {
    static const char* cached = []() -> const char* {
        for (const char* candidate : {"/usr/bin/bwrap", "/bin/bwrap"}) {
            if (::access(candidate, X_OK) != 0) continue;
            // Probe user namespace availability so restricted hosts report unavailable up front.
            // 探测非特权用户命名空间是否可用，避免受限环境误报沙箱可用后运行失败。
            try {
                const auto env = platform::child_environment({"PATH"});
                const std::vector<std::string> probe{candidate, "--ro-bind", "/", "/", "--", "/bin/true"};
                const int pid = platform::spawn_child(probe, env, {}, "probe");
                int status = 0;
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return candidate;
            } catch (...) {
            }
        }
        return nullptr;
    }();
    return cached;
}
#endif

int launch(int directory, const std::filesystem::path& root, const std::string& command, int writer,
           ShellSandbox sandbox, SandboxScratch& scratch, int input = -1) {
    auto env = platform::standard_child_environment();
    std::vector<std::string> args;
    if (sandbox != ShellSandbox::Off) {
        if (!shell_sandbox_info().available)
            throw std::runtime_error("Requested shell sandbox policy is unavailable on this platform. "
                                     "Use --sandbox off to run unsandboxed.");
#ifdef __APPLE__
        scratch = make_sandbox_scratch();
        // Override temp env vars to point at the per-command scratch directory.
        // 将临时目录环境变量指向本次命令专属的沙箱暂存目录。
        std::erase_if(env, [](const std::string& entry) {
            return entry.starts_with("TMPDIR=") || entry.starts_with("TEMP=") || entry.starts_with("TMP=");
        });
        env.push_back("TMPDIR=" + scratch.dir.native());
        env.push_back("TEMP=" + scratch.dir.native());
        env.push_back("TMP=" + scratch.dir.native());

        std::error_code ec;
        const auto canon_root = std::filesystem::canonical(root, ec);
        const auto& policy_root = ec ? root : canon_root;
        std::string sbpl_profile = "(version 1)(allow default)(deny network*)(deny file-write*)";
        if (sandbox == ShellSandbox::WorkspaceWrite) {
            sbpl_profile += "(allow file-write* (subpath \"" + escape_sbpl(policy_root.native()) +
                            "\") (subpath \"" + escape_sbpl(scratch.dir.native()) +
                            "\") (literal \"/dev/null\") (literal \"/dev/tty\"))";
            // Protect VCS metadata, agent config, and instruction files inside the workspace.
            // 保护工作区内的版本控制元数据、代理配置与项目指引文件不被命令修改。
            for (const char* name : {".git", ".mint", ".agents", ".claude", "AGENTS.md"}) {
                sbpl_profile += "(deny file-write* (subpath \"" +
                                escape_sbpl((policy_root / name).native()) + "\"))";
            }
        } else {
            sbpl_profile += "(allow file-write* (subpath \"" + escape_sbpl(scratch.dir.native()) +
                            "\") (literal \"/dev/null\") (literal \"/dev/tty\"))";
        }
        args = {"/usr/bin/sandbox-exec", "-p", std::move(sbpl_profile), "--"};
#elif defined(__linux__)
        const auto* bwrap = find_bwrap();
        if (!bwrap) throw std::runtime_error("Cannot locate bubblewrap.");
        // Point temp env vars at the sandbox tmpfs instead of host paths.
        // 将临时目录环境变量重置为沙箱内的 tmpfs。
        std::erase_if(env, [](const std::string& entry) {
            return entry.starts_with("TMPDIR=") || entry.starts_with("TEMP=") || entry.starts_with("TMP=");
        });
        env.emplace_back("TMPDIR=/tmp");
        env.emplace_back("TEMP=/tmp");
        env.emplace_back("TMP=/tmp");
        args = {bwrap, "--ro-bind", "/", "/", "--tmpfs", "/tmp"};
        if (sandbox == ShellSandbox::WorkspaceWrite) {
            args.insert(args.end(), {"--bind", root.native(), root.native()});
            std::error_code ec;
            for (const char* name : {".git", ".mint", ".agents", ".claude", "AGENTS.md"}) {
                const auto protected_path = root / name;
                if (std::filesystem::exists(protected_path, ec)) {
                    const auto native_path = protected_path.native();
                    args.insert(args.end(), {"--ro-bind", native_path, native_path});
                }
            }
        }
        args.insert(args.end(), {"--dev", "/dev", "--proc", "/proc", "--unshare-net", "--unshare-pid",
                                 "--die-with-parent", "--"});
#endif
    }
    args.insert(args.end(), {"/bin/sh", "-c", "--", command});
    return platform::spawn_child(args, env, {.output = writer, .input = input, .directory = directory, .merge_error = true},
                                 "Cannot start command in the workspace");
}

int capture(int fd, ProcessResult& result, std::size_t limit = 2 * output_half,
            std::size_t max_bytes = 2 * output_half, bool prefix_only = false) {
    char bytes[2 * output_half];
    const auto n = ::read(fd, bytes, std::min(sizeof(bytes), limit));
    if (n < 0) {
        if (errno == EAGAIN || errno == EINTR) return -errno;
        throw std::runtime_error("Cannot read command output");
    }
    if (prefix_only) {
        const auto room = max_bytes > result.output.size() ? max_bytes - result.output.size() : 0;
        const auto take = std::min(room, static_cast<std::size_t>(n));
        if (take) result.output.append(bytes, take);
        if (take < static_cast<std::size_t>(n)) result.truncated = true;
    } else {
        const auto chunk = static_cast<std::size_t>(n);
        if (chunk > 0) {
            const auto spill_room = spill_limit > result.full_output.size()
                                        ? spill_limit - result.full_output.size()
                                        : 0;
            const auto spill_take = std::min(spill_room, chunk);
            if (spill_take) result.full_output.append(bytes, spill_take);
            if (spill_take < chunk) result.full_output_truncated = true;
        }
        result.output.append(bytes, chunk);
        if (result.output.size() > 2 * output_half) {
            result.truncated = true;
            result.output.erase(output_half, result.output.size() - 2 * output_half);
        }
    }
    return static_cast<int>(n);
}

void drain_remaining(int read_fd, ProcessResult& result, std::size_t max_bytes,
                     bool prefix_only, const std::function<bool()>& cancelled) {
    int pending = 0;
    while (::ioctl(read_fd, FIONREAD, &pending) < 0) {
        if (errno != EINTR) throw std::runtime_error("Cannot inspect command output");
        check_cancelled(cancelled);
    }
    while (pending > 0) {
        check_cancelled(cancelled);
        const int n = capture(read_fd, result, static_cast<std::size_t>(pending), max_bytes, prefix_only);
        if (n == -EINTR) continue;
        if (n <= 0) break;
        pending -= n;
    }
    check_cancelled(cancelled);
}

ProcessResult monitor_child(Child& child, int read_fd, std::chrono::milliseconds timeout,
                            std::size_t max_bytes, bool prefix_only,
                            const std::function<bool()>& cancelled, int error_fd = -1) {
    using namespace std::chrono;
    // Drain both pipes fairly. Git diagnostics can arrive before, during or after its data.
    // 公平读取两个管道，Git 诊断可能在数据之前、期间或之后到达。
    pollfd readers[]{{read_fd, POLLIN, 0}, {error_fd, POLLIN, 0}};
    constexpr std::size_t diagnostic_limit = 4096;
    const auto start = steady_clock::now();
    ProcessResult result, errors;
    for (;;) {
        check_cancelled(cancelled);
        siginfo_t status{};
        if (::waitid(P_PID, static_cast<id_t>(child.pid), &status, WEXITED | WNOHANG | WNOWAIT) < 0) {
            if (errno == EINTR) continue;
            if (errno == ECHILD) child.pid = -1;
            throw std::runtime_error("Cannot check command status");
        }
        if (status.si_pid == child.pid) {
            if (status.si_code == CLD_EXITED) result.exit_code = status.si_status;
            else result.signal = status.si_status;
            break;
        }
        const auto remaining = timeout - duration_cast<milliseconds>(steady_clock::now() - start);
        if (remaining <= 0ms) {
            result.timed_out = true;
            break;
        }
        const auto delay = static_cast<int>(std::min(remaining, 25ms).count());
        const auto ready = ::poll(readers, 2, delay);
        if (ready < 0 && errno != EINTR) throw std::runtime_error("Cannot monitor command output");
        if (ready <= 0) continue;
        if (readers[0].revents && !capture(read_fd, result, 2 * output_half, max_bytes, prefix_only))
            readers[0].fd = -1;
        if (readers[1].revents && !capture(error_fd, errors, 2 * output_half, diagnostic_limit, true))
            readers[1].fd = -1;
    }
    child.stop();
    drain_remaining(read_fd, result, max_bytes, prefix_only, cancelled);
    if (error_fd >= 0) {
        drain_remaining(error_fd, errors, diagnostic_limit, true, cancelled);
        result.diagnostics = std::move(errors.output);
    }
    return result;
}
} // namespace（匿名命名空间）

ProcessResult ShellDirectory::run_git(const std::vector<std::string>& args, std::chrono::milliseconds timeout,
                                      std::size_t max_bytes, const std::function<bool()>& cancelled) const {
    check_cancelled(cancelled);
    verify_directory();
    auto env = platform::child_environment({"PATH", "HOME", "LANG", "LC_ALL"});
    // Prevent Git from taking optional locks or prompting on stdin.
    // 禁止 Git 获取可选锁或请求终端交互输入。
    env.emplace_back("GIT_OPTIONAL_LOCKS=0");
    env.emplace_back("GIT_TERMINAL_PROMPT=0");
    std::vector<std::string> argv{"git", "--no-pager", "-c", "core.fsmonitor=false",
                                 "-c", "core.untrackedCache=false", "-c", "diff.external=", "-c", "core.pager=cat"};
    argv.insert(argv.end(), args.begin(), args.end());
    Pipe pipe, errors;
    Child child{platform::spawn_child(argv, env, {.output = pipe.writer, .directory = fd_, .error = errors.writer},
                                      "Cannot start git.")};
    pipe.close_writer();
    errors.close_writer();
    return monitor_child(child, pipe.reader, timeout, max_bytes, true, cancelled, errors.reader);
}

ShellSandboxInfo shell_sandbox_info() noexcept {
#ifdef __APPLE__
    if (::access("/usr/bin/sandbox-exec", X_OK) == 0) return {true, "macOS Seatbelt (sandbox-exec)"};
    return {false, "unavailable"};
#elif defined(__linux__)
    if (find_bwrap()) return {true, "Linux bubblewrap (bwrap)"};
    return {false, "unavailable"};
#else
    return {false, "unavailable"};
#endif
}

ShellDirectory::ShellDirectory(const std::filesystem::path& root) : root_(root) {
    if (!root.is_absolute() || root.native().find('\0') != root.native().npos)
        throw std::invalid_argument("Invalid working directory");
    fd_ = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd_ < 0) throw std::runtime_error("Cannot open working directory");
}

ShellDirectory::~ShellDirectory() { ::close(fd_); }

void ShellDirectory::verify_directory() const {
    struct stat held{}, current{};
    if (::fstat(fd_, &held) || ::lstat(root_.c_str(), &current) ||
        held.st_dev != current.st_dev || held.st_ino != current.st_ino)
        throw std::runtime_error("Working directory changed during review.");
}

ProcessResult ShellDirectory::run(const std::string& command, std::chrono::milliseconds timeout,
                                  const std::function<bool()>& cancelled, ShellSandbox sandbox) const {
    using namespace std::chrono;
    check_cancelled(cancelled);
    if (command.empty() || command.find('\0') != command.npos || timeout <= 0ms)
        throw std::invalid_argument("Invalid command or timeout");
    verify_directory();
    Pipe pipe;
    SandboxScratch scratch;
    Child child{launch(fd_, root_, command, pipe.writer, sandbox, scratch)};
    pipe.close_writer();
    auto result = monitor_child(child, pipe.reader, timeout, 2 * output_half, false, cancelled);
    if (result.truncated) {
        result.output.insert(output_half, "\n[output truncated]\n");
    } else {
        result.full_output.clear();
        result.full_output.shrink_to_fit();
    }
    return result;
}

BackgroundProcess::BackgroundProcess(int pid, int read_fd, std::filesystem::path scratch_dir) noexcept
    : pid_(pid), read_fd_(read_fd), scratch_dir_(std::move(scratch_dir)) {
    if (read_fd_ >= 0) {
        // Continuously drain output so noisy jobs never stall on a full OS pipe buffer.
        // 持续排空后台进程输出，避免管道缓冲区写满导致进程挂死。
        reader_ = std::thread([this] { read_loop(); });
    }
}

BackgroundProcess::~BackgroundProcess() {
    platform::stop_child_group(pid_);
    finish_reader();
}

bool BackgroundProcess::truncated() const noexcept {
    const std::lock_guard lock(output_mutex_);
    return truncated_;
}

std::string BackgroundProcess::output() const {
    const std::lock_guard lock(output_mutex_);
    return output_;
}

void BackgroundProcess::read_loop() noexcept {
    char buffer[8192];
    while (!stop_reader_.load(std::memory_order_acquire)) {
        pollfd pfd{read_fd_, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, 25);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) continue;
        for (;;) {
            const auto n = ::read(read_fd_, buffer, sizeof(buffer));
            if (n > 0) {
                const std::lock_guard lock(output_mutex_);
                output_.append(buffer, static_cast<std::size_t>(n));
                if (output_.size() > background_output_limit) {
                    output_.erase(0, output_.size() - background_output_limit);
                    truncated_ = true;
                }
                continue;
            }
            if (n == 0) return;
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return;
        }
    }
}

void BackgroundProcess::finish_reader() noexcept {
    stop_reader_.store(true, std::memory_order_release);
    if (reader_.joinable()) reader_.join();
    drain();
    close_pipe();
    if (!scratch_dir_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(scratch_dir_, ec);
        scratch_dir_.clear();
    }
}

void BackgroundProcess::close_pipe() noexcept {
    if (read_fd_ >= 0) {
        ::close(read_fd_);
        read_fd_ = -1;
    }
}

void BackgroundProcess::drain() {
    if (read_fd_ < 0) return;
    char buffer[8192];
    // Bound a poll even when the producer keeps the pipe continuously readable.
    // 即使子进程持续写入管道，也限制每次轮询的读取量。
    for (std::size_t consumed = 0; consumed < background_output_limit;) {
        const auto n = ::read(read_fd_, buffer, sizeof(buffer));
        if (n > 0) {
            consumed += static_cast<std::size_t>(n);
            const std::lock_guard lock(output_mutex_);
            output_.append(buffer, static_cast<std::size_t>(n));
            if (output_.size() > background_output_limit) {
                output_.erase(0, output_.size() - background_output_limit);
                truncated_ = true;
            }
            continue;
        }
        if (n == 0) {
            close_pipe();
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        close_pipe();
        return;
    }
}

void BackgroundProcess::poll() {
    if (pid_ <= 0) return;
    siginfo_t status{};
    for (;;) {
        if (::waitid(P_PID, static_cast<id_t>(pid_), &status, WEXITED | WNOHANG | WNOWAIT) < 0) {
            if (errno == EINTR) continue;
            if (errno == ECHILD) {
                pid_ = -1;
                finish_reader();
            }
            return;
        }
        break;
    }
    if (status.si_pid == pid_) {
        if (status.si_code == CLD_EXITED) exit_code_ = status.si_status;
        else signal_ = status.si_status;
        platform::stop_child_group(pid_);
        finish_reader();
    }
}

bool BackgroundProcess::stop() {
    poll();
    if (pid_ <= 0) return false;
    signal_ = SIGKILL;
    platform::stop_child_group(pid_);
    finish_reader();
    return true;
}

std::unique_ptr<BackgroundProcess> ShellDirectory::spawn_background(const std::string& command,
                                                                    ShellSandbox sandbox) const {
    if (command.empty() || command.find('\0') != command.npos)
        throw std::invalid_argument("Invalid command");
    verify_directory();
    Pipe pipe;
    SandboxScratch scratch;
    Child child{launch(fd_, root_, command, pipe.writer, sandbox, scratch)};
    pipe.close_writer();
    auto process = std::make_unique<BackgroundProcess>(child.pid, pipe.reader, scratch.release());
    child.pid = -1;
    pipe.reader = -1;
    return process;
}

ProcessResult ShellDirectory::run_hook(const std::string& command, std::string_view stdin_payload,
                                       std::chrono::milliseconds timeout,
                                       const std::function<bool()>& cancelled,
                                       ShellSandbox sandbox) const {
    using namespace std::chrono;
    check_cancelled(cancelled);
    if (command.empty() || command.find('\0') != command.npos || timeout <= 0ms)
        throw std::invalid_argument("Invalid hook command or timeout");
    verify_directory();

    Pipe to_child(Pipe::Direction::ToChild);
    Pipe from_child;
    SandboxScratch scratch;
    Child child{launch(fd_, root_, command, from_child.writer, sandbox, scratch, to_child.reader)};
    from_child.close_writer();
    to_child.close_reader();

    const auto deadline = steady_clock::now() + timeout;
    ProcessResult result;
    std::size_t sent = 0;
    if (stdin_payload.empty()) to_child.close_writer();
    bool eof = false;

    // Multiplex stdin writes and stdout reads to prevent pipe-buffer deadlocks.
    // 复用 poll 同时处理标准输入写入与标准输出读取，避免管道缓冲区死锁。
    for (;;) {
        check_cancelled(cancelled);
        siginfo_t status{};
        if (::waitid(P_PID, static_cast<id_t>(child.pid), &status, WEXITED | WNOHANG | WNOWAIT) < 0) {
            if (errno == EINTR) continue;
            if (errno == ECHILD) child.pid = -1;
            throw std::runtime_error("Cannot check command status");
        }
        if (status.si_pid == child.pid) {
            if (status.si_code == CLD_EXITED) result.exit_code = status.si_status;
            else result.signal = status.si_status;
            break;
        }
        const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now());
        if (remaining <= 0ms) {
            result.timed_out = true;
            break;
        }
        pollfd pfds[2]{};
        nfds_t count = 0;
        const int read_idx = !eof ? static_cast<int>(count) : -1;
        if (!eof) pfds[count++] = {from_child.reader, POLLIN, 0};
        const int write_idx = to_child.writer >= 0 ? static_cast<int>(count) : -1;
        if (to_child.writer >= 0) pfds[count++] = {to_child.writer, POLLOUT, 0};

        const auto delay = static_cast<int>(std::min(remaining, 25ms).count());
        const int ready = ::poll(pfds, count, delay);
        if (ready < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("Cannot monitor hook process");
        }
        if (ready == 0) continue;
        if (read_idx >= 0 && (pfds[read_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            eof = capture(from_child.reader, result, 2 * output_half, 4096, true) == 0;
        }
        if (write_idx >= 0 && (pfds[write_idx].revents & (POLLOUT | POLLHUP | POLLERR))) {
            const auto written = to_child.write(stdin_payload.substr(sent));
            if (written > 0) {
                sent += static_cast<std::size_t>(written);
                if (sent >= stdin_payload.size()) to_child.close_writer();
            } else if (written < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                continue;
            } else {
                // Stop feeding stdin if the hook closed its input early.
                // 若钩子提前关闭输入端，停止写入并继续等待其退出状态。
                to_child.close_writer();
            }
        }
    }
    to_child.close_writer();
    child.stop();
    drain_remaining(from_child.reader, result, 4096, true, cancelled);
    return result;
}
} // namespace mint（命名空间结束）
