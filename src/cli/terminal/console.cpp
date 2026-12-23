#include "console_backend.h"
#include "core/text.h"

#include <atomic>
#include <csignal>
#include <stdexcept>

namespace mint::console {
ApprovalDecision detail::web_decision(std::string_view reply) {
    if (reply == "y" || reply == "yes") return {ApprovalDecision::Choice::AllowOnce, {}};
    if (reply == "a") return {ApprovalDecision::Choice::AllowSession, {}};
    return {};
}

namespace {

// The signal handler only sets a flag. The agent and HTTP client check it synchronously.
// 信号处理函数只设置标志，由代理循环和 HTTP 客户端同步检查。
std::atomic_flag interrupted{};
void interrupt(int) { interrupted.test_and_set(std::memory_order_relaxed); }
} // namespace（匿名命名空间）

TurnInterrupt::TurnInterrupt() {
    interrupted.clear(std::memory_order_relaxed);
    previous_ = std::signal(SIGINT, interrupt);
    if (previous_ == SIG_ERR) throw std::runtime_error("Cannot handle Ctrl+C");
}

TurnInterrupt::~TurnInterrupt() { std::signal(SIGINT, previous_); }

bool TurnInterrupt::cancelled() noexcept { return interrupted.test(std::memory_order_relaxed); }

namespace detail {

std::mutex& stderr_mutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

std::string format_output(std::string_view text, bool crlf) {
    auto safe = clean_output(text, BareCarriageReturn::Placeholder);
    if (!crlf) return safe;
    std::string bytes;
    bytes.reserve(safe.size());
    for (const char c : safe) {
        if (c == '\n') bytes += '\r';
        bytes += c;
    }
    return bytes;
}

void print_bytes_unlocked(FILE* stream, std::string_view text) {
    const auto bytes = format_output(text, false);
    std::fwrite(bytes.data(), 1, bytes.size(), stream);
    std::fflush(stream);
}

void print_bytes(FILE* stream, std::string_view text) {
    if (stream == stderr) {
        const std::lock_guard lock(stderr_mutex());
        print_bytes_unlocked(stream, text);
        return;
    }
    print_bytes_unlocked(stream, text);
}

const char* sgr_code(Style style) noexcept {
    switch (style) {
    case Style::Plain: return "";
    case Style::Bold: return "\x1b[1m";
    case Style::Dim: return "\x1b[2m";
    case Style::Red: return "\x1b[31m";
    case Style::Green: return "\x1b[32m";
    case Style::Yellow: return "\x1b[33m";
    case Style::Cyan: return "\x1b[36m";
    case Style::BoldCyan: return "\x1b[1;36m";
    }
    return "";
}

bool read_bytes(std::string& text, bool one_line) {
    text.clear();
    std::size_t size = 0;
    for (int ch; (ch = std::fgetc(stdin)) != EOF;) {
        if (++size > max_input) throw std::runtime_error("Input exceeds 1 MiB");
        if (ch == '\n') {
            if (text.ends_with('\r')) text.pop_back();
            if (one_line) return true;
        }
        text += static_cast<char>(ch);
    }
    if (std::ferror(stdin)) throw std::runtime_error("Cannot read stdin");
    return !text.empty();
}

} // namespace detail（命名空间结束）
} // namespace mint::console（命名空间结束）
