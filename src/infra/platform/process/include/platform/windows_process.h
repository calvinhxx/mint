#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mint::platform {

struct WindowsStart {
    std::filesystem::path directory;
    bool input = false;
    bool merge_error = false;
    bool capture_error = false;
    std::vector<const char*> extra_environment;
    bool git = false;
    bool allow_cmd_shim = false;
};

// Own a process tree and its redirected streams. No shell parsing is performed here.
// 管理进程树及其重定向流。这里不进行 Shell 解析。
class WindowsProcess {
public:
    WindowsProcess(const std::vector<std::string>& argv, const WindowsStart& options);
    ~WindowsProcess();
    WindowsProcess(const WindowsProcess&) = delete;
    WindowsProcess& operator=(const WindowsProcess&) = delete;

    // Parent streams never block. Zero means try later, minus one means closed.
    // 父端管道不阻塞。零表示稍后重试，负一表示已关闭。
    std::ptrdiff_t read(char* buffer, std::size_t size, bool error = false);
    std::ptrdiff_t write(std::string_view bytes);
    // Wait on overlapped I/O up to timeout. Returns >0 bytes, 0 on timeout/interrupt, -1 on EOF/closed.
    // 在超时时间内等待重叠 I/O。返回值 >0 表示字节数，0 表示超时或中断，-1 表示 EOF 或管道关闭。
    std::ptrdiff_t read_wait(char* buffer, std::size_t size, std::chrono::milliseconds timeout, bool error = false);
    std::ptrdiff_t write_wait(std::string_view bytes, std::chrono::milliseconds timeout);
    void interrupt_io() noexcept;
    void close_input() noexcept;
    bool wait(std::chrono::milliseconds timeout);
    int exit_code() const;
    void stop() noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace mint::platform（命名空间结束）
