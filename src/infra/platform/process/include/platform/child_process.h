#pragma once

#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace mint::platform {

// Only the parent's end is non-blocking. Both descriptors stay above the standard streams.
// 仅父进程一端使用非阻塞模式。两个描述符均避开标准流。
struct Pipe {
    enum class Direction { FromChild, ToChild };
    int reader = -1;
    int writer = -1;
    explicit Pipe(Direction direction = Direction::FromChild);
    ~Pipe();
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    void close_reader() noexcept;
    void close_writer() noexcept;
    // Write to a child without changing the host's SIGPIPE handler. Errors use errno.
    // 向子进程写入时不改变宿主的 SIGPIPE 处理器。通过 errno 报告错误。
    std::ptrdiff_t write(std::string_view bytes) const noexcept;
};

struct ChildIO {
    int output = -1;
    int input = -1;
    int directory = -1;
    bool merge_error = false;
    int error = -1;
};

std::vector<std::string> child_environment(std::initializer_list<const char*> keys,
                                           std::initializer_list<const char*> extra = {});
// Shared allowlist of non-secret runtime environment variables for child processes.
// 供子进程使用的非敏感运行时环境变量共享白名单。
std::vector<std::string> standard_child_environment(std::initializer_list<const char*> extra = {});
int spawn_child(const std::vector<std::string>& argv, const std::vector<std::string>& environment,
                ChildIO io, const std::string& failure);
void stop_child_group(int& pid) noexcept;

} // namespace mint::platform（命名空间结束）
