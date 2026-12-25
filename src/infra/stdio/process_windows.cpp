#include "stdio/process.h"
#include "core/cancellation.h"
#include "platform/windows_process.h"

#include <algorithm>
#include <utility>

namespace mint {
namespace {

// Wait on overlapped pipes in short bounded slices so cancellation stays responsive without busy spinning.
// 按短时间片等待重叠管道 I/O，在不空转的前提下保持取消响应。
std::size_t transfer(StdioProcess::Clock::time_point deadline, const StdioProcess::CancelledCheck& cancelled,
                     const std::string& label, bool writing, const auto& operation) {
    using namespace std::chrono_literals;
    for (;;) {
        check_cancelled(cancelled);
        const auto now = StdioProcess::Clock::now();
        if (now >= deadline)
            throw StdioTimeout(writing ? "Timed out writing to " + label + " server."
                                       : "Timed out waiting for " + label + " server response.");
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        const auto slice = std::clamp(remaining, 1ms, 50ms);
        const auto count = operation(slice);
        if (count > 0) return static_cast<std::size_t>(count);
        if (count < 0)
            throw std::runtime_error(label + (writing ? " server closed its input pipe."
                                                      : " server closed its output pipe."));
    }
}

} // namespace（匿名命名空间）

struct StdioProcess::Handle {
    platform::WindowsProcess child;
    Handle(const std::vector<std::string>& argv, std::initializer_list<const char*> extra)
        : child(argv, {.input = true, .extra_environment = extra, .allow_cmd_shim = true}) {}
};

StdioProcess::StdioProcess(const std::vector<std::string>& argv, std::string label,
                           std::initializer_list<const char*> extra_environment)
    : label_(std::move(label)) {
    if (argv.empty() || argv.front().empty())
        throw std::invalid_argument(label_ + " server command cannot be empty.");
    try {
        handle_ = std::make_unique<Handle>(argv, extra_environment);
    } catch (const std::runtime_error& error) {
        throw std::runtime_error("Cannot launch " + label_ + " server executable. " + error.what());
    }
}

StdioProcess::~StdioProcess() = default;

void StdioProcess::write(std::string_view payload, std::chrono::milliseconds timeout,
                         const CancelledCheck& cancelled) {
    if (!handle_) throw std::runtime_error(label_ + " server connection is closed.");
    const auto deadline = Clock::now() + timeout;
    while (!payload.empty()) {
        const auto n = transfer(deadline, cancelled, label_, true,
                                [&](std::chrono::milliseconds slice) { return handle_->child.write_wait(payload, slice); });
        payload.remove_prefix(n);
    }
}

void StdioProcess::read_into(std::string& buffered, Clock::time_point deadline,
                             const CancelledCheck& cancelled) {
    if (!handle_) throw std::runtime_error(label_ + " server connection is closed.");
    char bytes[8192];
    const auto n = transfer(deadline, cancelled, label_, false,
                            [&](std::chrono::milliseconds slice) {
                                return handle_->child.read_wait(bytes, sizeof bytes, slice);
                            });
    buffered.append(bytes, n);
}

void StdioProcess::close() noexcept { handle_.reset(); }

} // namespace mint（命名空间结束）
