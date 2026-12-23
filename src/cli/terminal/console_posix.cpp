#include "console_backend.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include <poll.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

namespace mint::console {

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
    const bool job = kind == Approval::Job;
    const bool command = kind == Approval::Command || job;
    const bool undo = kind == Approval::Undo;
    const bool web = kind == Approval::Web || kind == Approval::Search;
    if (web) enable_approvals();
    print_styled(stderr, Style::BoldCyan,
                 web ? "\n--- Mint web access ---\n" :
                 undo ? "\n\n--- Mint undo preview ---\n" :
                 command ? "\n\n--- Mint command preview ---\n" : "\n\n--- Mint change preview ---\n");
    if (kind == Approval::Edit) print_diff(stderr, preview);
    else print(stderr, preview);
    // Never accept a queued line from a pasted prompt as approval.
    // 不能把粘贴提问时排队的下一行当作用户批准。
    if (std::ferror(stderr)) throw std::runtime_error("Cannot display or confirm this action.");
    while (tcflush(STDIN_FILENO, TCIFLUSH) != 0) {
        if (errno != EINTR) throw std::runtime_error("Cannot display or confirm this action.");
        check_cancelled(cancelled);
    }
    if (!undo && !web) {
        print(stderr, job ? "a = this exact background command for this session" :
                      command ? "t = this exact command for this turn, a = this exact command for this session" :
                                "f = this file for this session, t = all edits this turn, a = all edits this session");
        print(stderr, " · n REASON = decline with feedback\n");
    }
    print(stderr, web ? detail::web_prompt(kind) : undo ? "Undo this checkpoint? [undo/N] " :
                  command ? "Run this command? [run/N] " : "Apply this change? [y/N] ");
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
        if (web) return detail::web_decision(reply);
        if (undo) {
            return {reply == "undo" ? ApprovalDecision::Choice::AllowOnce : ApprovalDecision::Choice::Deny, {}};
        }
        if (command ? reply == "run" : (reply == "y" || reply == "yes"))
            return {ApprovalDecision::Choice::AllowOnce, {}};
        if (reply == "a" || reply == "always")
            return {ApprovalDecision::Choice::AllowSession, {}};
        if (reply == "f" && kind == Approval::Edit) return {ApprovalDecision::Choice::AllowFile, {}};
        if (reply == "t" && !job) return {ApprovalDecision::Choice::AllowTurn, {}};
        // Accept "n <reason>" or "no <reason>" to pass concise rejection guidance back to the model.
        // 支持输入 "n <理由>" 或 "no <理由>"，将拒绝反馈传回给模型。
        std::string_view reason;
        if (reply.starts_with("n ")) reason = reply.substr(2);
        else if (reply.starts_with("no ")) reason = reply.substr(3);
        while (!reason.empty() && (reason.front() == ' ' || reason.front() == '\t')) reason.remove_prefix(1);
        while (!reason.empty() && (reason.back() == ' ' || reason.back() == '\t')) reason.remove_suffix(1);
        return {ApprovalDecision::Choice::Deny,
                reason.empty() ? std::string{} : truncate_utf8(clean_output(reason), 256)};
    }
}

bool confirm(Approval kind, std::string_view preview, const std::function<bool()>& cancelled) {
    return confirm_decision(kind, preview, cancelled).choice != ApprovalDecision::Choice::Deny;
}

bool supports_color(FILE* stream) noexcept {
    if (!is_terminal(stream)) return false;
    if (const auto* no_color = std::getenv("NO_COLOR"); no_color && *no_color) return false;
    const auto* term = std::getenv("TERM");
    return term && *term && std::strcmp(term, "dumb") != 0;
}

void print(FILE* stream, std::string_view text) { detail::print_bytes(stream, text); }

namespace {

void print_styled_unlocked(FILE* stream, Style style, std::string_view text) {
    const auto safe = detail::format_output(text, false);
    if (safe.empty()) return;
    if (style == Style::Plain || !supports_color(stream)) {
        std::fwrite(safe.data(), 1, safe.size(), stream);
        std::fflush(stream);
        return;
    }
    const char* code = detail::sgr_code(style);
    // Emit styling around each non-empty line so resets never bleed across newlines.
    // 在每个非空行外包裹样式码，避免跨行样式残留并保持行内文本完整。
    std::size_t pos = 0;
    while (pos < safe.size()) {
        const auto nl = safe.find('\n', pos);
        const auto line = std::string_view(safe).substr(pos, nl == safe.npos ? safe.size() - pos : nl - pos);
        if (!line.empty()) {
            std::fputs(code, stream);
            std::fwrite(line.data(), 1, line.size(), stream);
            std::fputs("\x1b[0m", stream);
        }
        if (nl == safe.npos) break;
        std::fputc('\n', stream);
        pos = nl + 1;
    }
    std::fflush(stream);
}

} // namespace（匿名命名空间）

void print_styled(FILE* stream, Style style, std::string_view text) {
    if (stream == stderr) {
        const std::lock_guard lock(detail::stderr_mutex());
        print_styled_unlocked(stream, style, text);
        return;
    }
    print_styled_unlocked(stream, style, text);
}

void print_diff(FILE* stream, std::string_view diff) {
    auto emit = [&] {
        if (!supports_color(stream)) {
            detail::print_bytes_unlocked(stream, diff);
            return;
        }
        std::size_t pos = 0;
        while (pos < diff.size()) {
            const auto nl = diff.find('\n', pos);
            const auto len = nl == diff.npos ? diff.size() - pos : nl - pos;
            const auto line = diff.substr(pos, len);
            Style style = Style::Plain;
            if (line.starts_with("+++ ") || line.starts_with("--- ")) style = Style::Bold;
            else if (line.starts_with("@@ ")) style = Style::Cyan;
            else if (line.starts_with('+')) style = Style::Green;
            else if (line.starts_with('-')) style = Style::Red;
            print_styled_unlocked(stream, style, line);
            if (nl == diff.npos) break;
            std::fputc('\n', stderr == stream ? stderr : stream);
            pos = nl + 1;
        }
        std::fflush(stream);
    };
    if (stream == stderr) {
        const std::lock_guard lock(detail::stderr_mutex());
        emit();
        return;
    }
    emit();
}

void draw_status(std::string_view text) {
    if (!supports_color(stderr)) return;
    const std::lock_guard lock(detail::stderr_mutex());
    const auto safe = detail::format_output(text, false);
    std::fputs("\r\x1b[K\x1b[2m", stderr);
    std::fwrite(safe.data(), 1, safe.size(), stderr);
    std::fputs("\x1b[0m", stderr);
    std::fflush(stderr);
}

void clear_status() {
    if (!supports_color(stderr)) return;
    const std::lock_guard lock(detail::stderr_mutex());
    std::fputs("\r\x1b[K", stderr);
    std::fflush(stderr);
}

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
