#pragma once

#include "workspace/process.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mint {
namespace platform { class WindowsProcess; }

struct ProcessResult {
    static constexpr std::size_t preview_bytes = 8192;
    void capture(std::string_view bytes, std::size_t limit, bool prefix_only);
    void finish_preview();
    int exit_code = 0;
    int signal = 0;
    bool timed_out = false;
    bool truncated = false;
    std::string output;
    std::string full_output;
    bool full_output_truncated = false;
    std::string diagnostics{};
};

// Owns a session-scoped background process group and its non-blocking output pipe.
// 持有会话级后台进程组及其非阻塞输出管道。
class BackgroundProcess {
public:
#ifdef _WIN32
    explicit BackgroundProcess(std::unique_ptr<platform::WindowsProcess> process);
#else
    BackgroundProcess(int pid, int read_fd, std::filesystem::path scratch_dir = {}) noexcept;
#endif
    BackgroundProcess(const BackgroundProcess&) = delete;
    BackgroundProcess& operator=(const BackgroundProcess&) = delete;
    ~BackgroundProcess();

    void poll();
    bool stop();
    bool running() const noexcept;
    int exit_code() const noexcept { return exit_code_; }
    int signal() const noexcept { return signal_; }
    bool truncated() const noexcept;
    std::string output() const;

private:
    void read_loop() noexcept;
    void finish_reader() noexcept;
    void append(std::string_view bytes);
    static constexpr std::size_t output_limit = 256 * 1024;
#ifdef _WIN32
    std::unique_ptr<platform::WindowsProcess> process_;
#else
    void drain();
    void close_pipe() noexcept;

    int pid_ = -1;
    int read_fd_ = -1;
    std::filesystem::path scratch_dir_;
#endif
    int exit_code_ = 0;
    int signal_ = 0;
    mutable std::mutex output_mutex_;
    bool truncated_ = false;
    std::string output_;
    std::atomic<bool> stop_reader_{false};
    std::thread reader_;
};

ShellSandboxInfo shell_sandbox_info() noexcept;
// Pin the directory before asking. Run only the approved command, using the same handle.
// 审批前固定工作目录。执行时使用同一目录句柄，且仅运行已经批准的命令。
class ShellDirectory {
public:
    explicit ShellDirectory(const std::filesystem::path& root);
    ShellDirectory(const ShellDirectory&) = delete;
    ShellDirectory& operator=(const ShellDirectory&) = delete;
    ~ShellDirectory();

    ProcessResult run(const std::string& command, std::chrono::milliseconds timeout,
                      const std::function<bool()>& cancelled = {},
                      ShellSandbox sandbox = ShellSandbox::Off,
                      const std::filesystem::path& cwd = {},
                      const std::function<void(std::string_view)>& on_output = {}) const;
    std::unique_ptr<BackgroundProcess> spawn_background(const std::string& command,
                                                        ShellSandbox sandbox = ShellSandbox::Off) const;
    ProcessResult run_git(const std::vector<std::string>& args, std::chrono::milliseconds timeout,
                          std::size_t max_bytes, const std::function<bool()>& cancelled) const;
    ProcessResult run_hook(const std::string& command, std::string_view stdin_payload,
                           std::chrono::milliseconds timeout, const std::function<bool()>& cancelled = {},
                           ShellSandbox sandbox = ShellSandbox::Off) const;
private:
    void verify_directory() const;
    std::filesystem::path root_;
#ifdef _WIN32
    struct Directory;
    std::unique_ptr<Directory> directory_;
#else
    int fd_;
#endif
};

} // namespace mint（命名空间结束）
