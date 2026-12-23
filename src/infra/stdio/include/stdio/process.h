#pragma once

#include <chrono>
#include <functional>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

std::vector<std::string> split_server_command(std::string_view line, std::string_view label);

struct StdioTimeout : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A byte stream owns one child process. Each protocol owns its framing and message limits.
// 字节流管理一个子进程，帧格式和消息上限由各协议负责。
class StdioProcess {
public:
    using Clock = std::chrono::steady_clock;
    using CancelledCheck = std::function<bool()>;

    StdioProcess(const std::vector<std::string>& argv, std::string label,
                 std::initializer_list<const char*> extra_environment = {});
    ~StdioProcess();
    StdioProcess(const StdioProcess&) = delete;
    StdioProcess& operator=(const StdioProcess&) = delete;

    void write(std::string_view bytes, std::chrono::milliseconds timeout, const CancelledCheck& cancelled);
    void read_into(std::string& buffer, Clock::time_point deadline, const CancelledCheck& cancelled);
    void close() noexcept;

private:
    struct Handle;
    std::unique_ptr<Handle> handle_;
    std::string label_;
};

} // namespace mint（命名空间结束）
