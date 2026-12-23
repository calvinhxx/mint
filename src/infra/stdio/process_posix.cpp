#include "stdio/process.h"
#include "core/cancellation.h"
#include "platform/child_process.h"

#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <stdexcept>
#include <unistd.h>
#include <utility>

namespace mint {
namespace {

// Each operation keeps one deadline across short transfers, interruptions and cancellation polls.
// 短读写、中断重试和取消轮询均沿用本次操作的截止时间。
void wait_ready(pollfd descriptor, StdioProcess::Clock::time_point deadline,
                const StdioProcess::CancelledCheck& cancelled, const std::string& label) {
    using namespace std::chrono;
    const bool writing = descriptor.events == POLLOUT;
    for (;;) {
        check_cancelled(cancelled);
        const auto remaining = ceil<milliseconds>(deadline - StdioProcess::Clock::now());
        if (remaining <= 0ms)
            throw StdioTimeout(writing ? "Timed out writing to " + label + " server."
                                       : "Timed out waiting for " + label + " server response.");
        const auto delay = static_cast<int>(std::min(remaining, 25ms).count());
        const int ready = ::poll(&descriptor, 1, delay);
        if (ready > 0) return;
        if (ready < 0 && errno != EINTR)
            throw std::runtime_error(writing ? "Failed waiting to write to " + label + " server."
                                             : "Failed waiting for " + label + " server response.");
    }
}

} // namespace（匿名命名空间）

struct StdioProcess::Handle {
    platform::Pipe input{platform::Pipe::Direction::ToChild};
    platform::Pipe output;
    int pid = -1;

    ~Handle() { platform::stop_child_group(pid); }
};

StdioProcess::StdioProcess(const std::vector<std::string>& argv, std::string label,
                           std::initializer_list<const char*> extra_environment)
    : label_(std::move(label)) {
    if (argv.empty() || argv.front().empty())
        throw std::invalid_argument(label_ + " server command cannot be empty.");
    handle_ = std::make_unique<Handle>();
    const auto env = platform::standard_child_environment(extra_environment);
    handle_->pid = platform::spawn_child(argv, env, {.output = handle_->output.writer, .input = handle_->input.reader},
                                         "Cannot launch " + label_ + " server executable.");
    handle_->input.close_reader();
    handle_->output.close_writer();
}

StdioProcess::~StdioProcess() = default;

void StdioProcess::write(std::string_view payload, std::chrono::milliseconds timeout,
                         const CancelledCheck& cancelled) {
    if (!handle_) throw std::runtime_error(label_ + " server connection is closed.");
    const auto deadline = Clock::now() + timeout;
    while (!payload.empty()) {
        wait_ready({handle_->input.writer, POLLOUT, 0}, deadline, cancelled, label_);
        const auto written = handle_->input.write(payload);
        if (written > 0) {
            payload.remove_prefix(static_cast<std::size_t>(written));
            continue;
        }
        if (written < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        throw std::runtime_error(label_ + " server closed its input pipe.");
    }
}

void StdioProcess::read_into(std::string& buffered, Clock::time_point deadline,
                             const CancelledCheck& cancelled) {
    if (!handle_) throw std::runtime_error(label_ + " server connection is closed.");
    char buffer[8192];
    for (;;) {
        wait_ready({handle_->output.reader, POLLIN, 0}, deadline, cancelled, label_);
        const auto count = ::read(handle_->output.reader, buffer, sizeof(buffer));
        if (count > 0) {
            buffered.append(buffer, static_cast<std::size_t>(count));
            return;
        }
        if (count == 0) throw std::runtime_error(label_ + " server closed its output pipe.");
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        throw std::runtime_error("Failed reading from " + label_ + " server.");
    }
}

void StdioProcess::close() noexcept {
    handle_.reset();
}

} // namespace mint（命名空间结束）
