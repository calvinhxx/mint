#include "console_backend.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>

#include <poll.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

namespace mint::console {

namespace {
// The signal handler only sets a flag. The agent and HTTP client check it synchronously.
// 信号处理函数只设置标志，由代理循环和 HTTP 客户端同步检查。
std::atomic_flag interrupted{};
std::mutex interrupt_mutex;
int guard_depth = 0;
struct sigaction saved_action{};
void interrupt(int) { interrupted.test_and_set(std::memory_order_relaxed); }
} // namespace（匿名命名空间）

TurnInterrupt::TurnInterrupt() {
    const std::lock_guard lock(interrupt_mutex);
    if (guard_depth == 0) {
        interrupted.clear(std::memory_order_relaxed);
        struct sigaction action{};
        action.sa_handler = interrupt;
        sigemptyset(&action.sa_mask);
        // Disable SA_RESTART so Ctrl+C interrupts blocking reads such as ask_user.
        // 不设置 SA_RESTART，确保 Ctrl+C 能打断 ask_user 等阻塞读取。
        action.sa_flags = 0;
        if (sigaction(SIGINT, &action, &saved_action) != 0)
            throw std::runtime_error("Cannot handle Ctrl+C");
    }
    ++guard_depth;
    active_ = true;
}

TurnInterrupt::~TurnInterrupt() {
    if (!active_) return;
    const std::lock_guard lock(interrupt_mutex);
    if (--guard_depth == 0) sigaction(SIGINT, &saved_action, nullptr);
}

bool TurnInterrupt::cancelled() noexcept { return interrupted.test(std::memory_order_relaxed); }

void initialize() {
    // Prepare terminal input before the first read, including on-demand web approvals.
    // 第一次读取前准备终端输入，确保按需联网审批也不会读到缓冲区的旧输入。
    if (is_terminal() && std::setvbuf(stdin, nullptr, _IONBF, 0) != 0)
        throw std::runtime_error("Cannot prepare the terminal for approvals.");
}
bool is_terminal(FILE* stream) { return isatty(fileno(stream)); }
std::string argument(const char* value) { return value; }

void enable_approvals() {
    struct stat input{}, output{};
    if (!is_terminal(stdin) || !is_terminal(stderr) ||
        fstat(STDIN_FILENO, &input) || fstat(STDERR_FILENO, &output) || input.st_rdev != output.st_rdev)
        throw std::runtime_error("Approvals require stdin and stderr on the same terminal.");
}

bool read_secret(std::string_view prompt, const std::function<void(std::string_view)>& consume) {
    // Keep the secret out of the editor, history, command arguments and redirected streams.
    // 密钥不进入编辑器、历史、命令参数或重定向的输入输出流。
    enable_approvals();
    TurnInterrupt interrupt;
    struct Secret {
        char data[4098]{};
        ~Secret() {
            volatile char* memory = data;
            for (std::size_t i = 0; i < sizeof(data); ++i) memory[i] = 0;
        }
    } value;
    ssize_t count = 0;
    {
        termios current{};
        if (tcgetattr(STDIN_FILENO, &current) != 0 || !(current.c_lflag & ICANON))
            throw std::runtime_error("Use an interactive line terminal to set a Keychain key.");
        auto hidden = current;
        hidden.c_lflag &= ~static_cast<tcflag_t>(ECHO | ECHONL);
        if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden) != 0)
            throw std::runtime_error("Cannot disable input echo.");
        struct Restore {
            termios mode;
            ~Restore() {
                while (tcsetattr(STDIN_FILENO, TCSAFLUSH, &mode) != 0 && errno == EINTR) {}
            }
        } restore{current};
        print(stderr, prompt);
        if (std::ferror(stderr)) throw std::runtime_error("Cannot display Keychain prompt.");
        for (;;) {
            check_cancelled(TurnInterrupt::cancelled);
            pollfd input{STDIN_FILENO, POLLIN, 0};
            const auto ready = poll(&input, 1, 100);
            if (!ready || (ready < 0 && errno == EINTR)) continue;
            if (ready < 0 || !(input.revents & POLLIN)) throw Cancelled{};
            count = ::read(STDIN_FILENO, value.data, sizeof(value.data));
            break;
        }
    }
    print(stderr, "\n");
    check_cancelled(TurnInterrupt::cancelled);
    if (count <= 1) return false;
    const auto size = static_cast<std::size_t>(count);
    if (size > 4097 || value.data[size - 1] != '\n') throw std::runtime_error("Incomplete API key.");
    consume({value.data, size - 1});
    return true;
}

ApprovalDecision confirm_decision(Approval kind, std::string_view preview,
                                  const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    if (kind == Approval::Web || kind == Approval::Search) enable_approvals();
    print_styled(stderr, Style::BoldCyan, detail::approval_heading(kind));
    if (kind == Approval::Edit) print_diff(stderr, preview);
    else print(stderr, preview);
    // Never accept a queued line from a pasted prompt as approval.
    // 不能把粘贴提问时排队的下一行当作用户批准。
    if (std::ferror(stderr)) throw std::runtime_error("Cannot display or confirm this action.");
    while (tcflush(STDIN_FILENO, TCIFLUSH) != 0) {
        if (errno != EINTR) throw std::runtime_error("Cannot display or confirm this action.");
        check_cancelled(cancelled);
    }
    print(stderr, detail::approval_prompt(kind));
    if (std::ferror(stderr)) throw std::runtime_error("Cannot display approval prompt.");
    pollfd input{STDIN_FILENO, POLLIN, 0};
    while (true) {
        check_cancelled(cancelled);
        const auto ready = poll(&input, 1, 100);
        if (!ready || (ready < 0 && errno == EINTR)) continue;
        if (ready < 0 || !(input.revents & POLLIN)) throw Cancelled{};
        char line[512];
        const auto count = ::read(STDIN_FILENO, line, sizeof(line));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw Cancelled{};
        std::string_view reply(line, static_cast<std::size_t>(count));
        if (!reply.ends_with('\n')) {
            while (tcflush(STDIN_FILENO, TCIFLUSH) != 0 && errno == EINTR) {}
        }
        while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) reply.remove_suffix(1);
        check_cancelled(cancelled);
        return detail::approval_decision(kind, reply);
    }
}

bool supports_color(FILE* stream) noexcept {
    if (!is_terminal(stream)) return false;
    if (const auto* no_color = std::getenv("NO_COLOR"); no_color && *no_color) return false;
    const auto* term = std::getenv("TERM");
    return term && *term && std::strcmp(term, "dumb") != 0;
}

TerminalOutput::TerminalOutput() = default;
TerminalOutput::~TerminalOutput() = default;

bool detail::write_terminal_unlocked(FILE* stream, std::string_view bytes) { return write_bytes(stream, bytes); }

// Canonical input is edited and echoed by the terminal until the user submits it.
// 规范模式下由终端负责编辑和回显，直到用户提交整行。
std::string detail::pending_draft() { return {}; }
void detail::preview_input(std::string) {}

bool can_queue_input() {
    termios mode{};
    struct stat input{}, output{};
    return is_terminal(stdin) && is_terminal(stderr) &&
           !fstat(STDIN_FILENO, &input) && !fstat(STDERR_FILENO, &output) &&
           input.st_rdev == output.st_rdev && !tcgetattr(STDIN_FILENO, &mode) && (mode.c_lflag & ICANON);
}

std::optional<std::string> pending_line() {
    // Only complete, submitted terminal lines can be queued. Approval prompts own stdin separately.
    // 仅将终端已提交的整行加入队列，审批提示单独占用标准输入。
    pollfd input{STDIN_FILENO, POLLIN, 0};
    if (::poll(&input, 1, 0) <= 0 || !(input.revents & POLLIN)) return {};
    char bytes[8192];
    const auto size = ::read(STDIN_FILENO, bytes, sizeof(bytes));
    if (size <= 0) return std::string("/cancel");
    std::string line(bytes, static_cast<std::size_t>(size));
    if (!line.ends_with('\n') || !is_text(line) || unsafe_display(line)) return std::string{};
    line.pop_back();
    return line;
}

bool read_input(std::string& text) { return detail::read_bytes(text, is_terminal()); }

} // namespace mint::console（命名空间结束）
