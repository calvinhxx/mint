#include "terminal_input.h"
#include "cli/console.h"

#include <csignal>
#include <cstdlib>
#include <utility>
#include <cerrno>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

namespace mint {
namespace {
constexpr int timeout = -2;
constexpr char paste_enable[] = "\x1b[?2004h";
constexpr char paste_disable[] = "\x1b[?2004l";

struct SignalState {
    volatile sig_atomic_t active = 0;
    volatile sig_atomic_t resumed = 0;
    volatile sig_atomic_t tstp_installed = 0;
    termios original{};
    termios raw{};
    struct sigaction prev_term{};
    struct sigaction prev_hup{};
    struct sigaction prev_quit{};
    struct sigaction prev_tstp{};
    struct sigaction prev_cont{};
};

SignalState g_terminal_signals;

void write_signal_safe(int fd, const char* data, std::size_t size) noexcept {
    while (size) {
        const auto n = ::write(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
}

void restore_termios_safe(const termios& state) noexcept {
    while (tcsetattr(STDIN_FILENO, TCSANOW, &state) < 0 && errno == EINTR) {}
}

void handle_terminal_signal(int sig) noexcept {
    const int saved_errno = errno;
    if (!g_terminal_signals.active) {
        errno = saved_errno;
        return;
    }
    if (sig == SIGCONT) {
        restore_termios_safe(g_terminal_signals.raw);
        write_signal_safe(STDERR_FILENO, paste_enable, sizeof(paste_enable) - 1);
        if (g_terminal_signals.tstp_installed) {
            struct sigaction sa{};
            sa.sa_handler = &handle_terminal_signal;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGTSTP, &sa, nullptr);
        }
        g_terminal_signals.resumed = 1;
        errno = saved_errno;
        return;
    }
    write_signal_safe(STDERR_FILENO, paste_disable, sizeof(paste_disable) - 1);
    restore_termios_safe(g_terminal_signals.original);
    if (sig != SIGTSTP) g_terminal_signals.active = 0;
    struct sigaction def{};
    def.sa_handler = SIG_DFL;
    sigemptyset(&def.sa_mask);
    sigaction(sig, &def, nullptr);
    ::raise(sig);
    errno = saved_errno;
}

void install_signal(int sig, struct sigaction& previous, volatile sig_atomic_t* flag = nullptr) noexcept {
    struct sigaction current{};
    if (sigaction(sig, nullptr, &current) != 0) return;
    previous = current;
    if (current.sa_handler == SIG_IGN && sig != SIGCONT) return;
    struct sigaction sa{};
    sa.sa_handler = &handle_terminal_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sig, &sa, nullptr) == 0 && flag) *flag = 1;
}

void restore_signal(int sig, const struct sigaction& previous) noexcept {
    sigaction(sig, &previous, nullptr);
}
} // namespace（匿名命名空间）

// Keep bytes after a paste terminator for the next key in this prompt only.
// 粘贴结束标记后的字节只用于本次输入框中的后续按键。
struct TerminalInput::Mode {
    termios original{};
    unsigned char bytes[4096];
    std::size_t offset = 0;
    std::size_t count = 0;
    int read_byte(int milliseconds);
    Event character(int byte);
    Event escape();
    Event paste();
};

// Poll in short intervals so an external SIGINT also cancels a quiet terminal.
// 短间隔轮询，确保终端没有输入时外部 SIGINT 也能取消当前操作。
int TerminalInput::Mode::read_byte(int milliseconds) {
    pollfd source{STDIN_FILENO, POLLIN, 0};
    while (!console::TurnInterrupt::cancelled()) {
        if (offset < count) return bytes[offset++];
        const int result = ::poll(&source, 1, milliseconds);
        if (!result) return timeout;
        if (result < 0 && errno == EINTR) continue;
        if (result < 0 || !(source.revents & POLLIN)) break;
        const auto n = ::read(STDIN_FILENO, bytes, sizeof(bytes));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        offset = 0;
        count = static_cast<std::size_t>(n);
    }
    return -1;
}

// Always drain a bracketed paste before emitting a single edit, even after crossing the limit.
// 即使超过上限，也要读完括号粘贴再返回一个编辑事件，避免剩余内容变成按键。
TerminalInput::Event TerminalInput::Mode::paste() {
    constexpr std::string_view end = "\x1b[201~";
    constexpr auto limit = console::max_input;
    std::size_t matched = 0;
    bool too_long = false, cr = false, invalid = false, interrupted = false;
    std::string text;
    for (;;) {
        const int byte = read_byte(100);
        // Ctrl+C can also stop a paste whose terminal never sent the closing marker.
        // 若终端未发出粘贴结束标记，Ctrl+C 仍可中止粘贴。
        if (byte == timeout && interrupted) return {Key::Interrupt};
        if (byte == timeout) continue;
        if (byte < 0) return {Key::Cancel};
        if (byte == 3) interrupted = true;
        if (byte == end[matched]) {
            if (++matched == end.size()) break;
            continue;
        }
        // A partial terminator contained a raw Escape. Reject the paste instead of running it.
        // 未匹配完整的结束标记含有原始转义字符，拒绝该段粘贴以免执行控制序列。
        if (matched) invalid = true;
        matched = byte == end.front() ? 1 : 0;
        if (too_long || invalid || interrupted) continue;
        const bool skip = cr && byte == '\n';
        cr = byte == '\r';
        if (skip) continue;
        if (text.size() == limit) too_long = true;
        else text += cr ? '\n' : static_cast<char>(byte);
    }
    if (interrupted) return {Key::Interrupt};
    if (too_long) return {Key::TooLong};
    if (invalid) return {Key::Ignore};
    return text_event(std::move(text), Key::Paste);
}

TerminalInput::Event TerminalInput::Mode::escape() {
    // A bare Escape is a command. CSI and SS3 may arrive in several reads.
    // 单独按 Esc 是取消命令，CSI 和 SS3 序列可能分多次到达。
    const int prefix = read_byte(65);
    if (prefix == timeout) return {Key::Escape};
    if (prefix < 0) return {Key::Cancel};
    if (prefix == 3) return {Key::Interrupt};
    if (prefix == '\r' || prefix == '\n') return {Key::Newline};
    if (prefix != '[' && prefix != 'O') return {Key::Ignore};
    std::string params;
    while (params.size() < 32) {
        const int byte = read_byte(65);
        if (byte == timeout) return {Key::Ignore};
        if (byte < 0) return {Key::Cancel};
        if (byte >= 0x20 && byte < 0x40) {
            params += static_cast<char>(byte);
            continue;
        }
        switch (byte) {
        case 'A': return {Key::Up};
        case 'B': return {Key::Down};
        case 'C': return {Key::Right};
        case 'D': return {Key::Left};
        case 'H': return {Key::Home};
        case 'F': return {Key::End};
        case 'Z': return {Key::BackTab};
        case 'u':
            if (params == "13;2" || params == "13;3") return {Key::Newline};
            break;
        case '~':
            if (params == "1" || params == "7") return {Key::Home};
            if (params == "3") return {Key::Delete};
            if (params == "4" || params == "8") return {Key::End};
            if (params == "5") return {Key::PageUp};
            if (params == "6") return {Key::PageDown};
            if (params == "27;2;13" || params == "27;3;13") return {Key::Newline};
            if (params == "200") return paste();
            break;
        }
        return {Key::Ignore};
    }
    return {Key::Ignore};
}

TerminalInput::Event TerminalInput::Mode::character(int byte) {
    if (byte < 0) return {Key::Cancel};
    if (byte == 27) return escape();
    if (byte == 26) {
        if (g_terminal_signals.tstp_installed) ::raise(SIGTSTP);
        return {Key::Ignore};
    }
    if (byte < 32 || byte == 127) return control(byte);
    if (byte < 128) return {Key::Text, std::string(1, static_cast<char>(byte))};
    if (byte < 0xc2 || byte > 0xf4) return {Key::Ignore};
    const std::size_t length = byte < 0xe0 ? 2 : byte < 0xf0 ? 3 : 4;
    std::string text(1, static_cast<char>(byte));
    while (text.size() < length) {
        const int next = read_byte(100);
        if (next == timeout) return {Key::Ignore};
        if (next < 0) return {Key::Cancel};
        if ((next & 0xc0) != 0x80) return {Key::Ignore};
        text += static_cast<char>(next);
    }
    return text_event(std::move(text));
}

TerminalInput::Size TerminalInput::size() {
    winsize screen{};
    if (::ioctl(STDERR_FILENO, TIOCGWINSZ, &screen) < 0) return {};
    return {screen.ws_col, screen.ws_row};
}

TerminalInput::Probe TerminalInput::probe_native(Size screen, Mode* original) {
    const auto* term = std::getenv("TERM");
    if (!term || !*term) return {Input::Line, {}, "TERM is unset"};
    struct stat in{}, out{};
    if (fstat(STDIN_FILENO, &in) || fstat(STDERR_FILENO, &out))
        return {Input::Line, {}, "cannot inspect terminal devices"};
    if (in.st_rdev != out.st_rdev) return {Input::Line, {}, "stdin and stderr use different terminals"};
    termios attributes{};
    if (tcgetattr(STDIN_FILENO, &attributes)) return {Input::Line, {}, "terminal settings unavailable"};
    if (original) original->original = attributes;
    return {Input::Interactive, screen, "POSIX, bracketed paste requested"};
}

TerminalInput::TerminalInput(Pending pending) {
    auto mode = std::make_unique<Mode>();
    const auto status = probe(mode.get());
    if (status.input != Input::Interactive) return;
    previous_ = status.screen;
    auto raw = mode->original;
    raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ECHONL | ISIG | IEXTEN);
    raw.c_iflag &= ~static_cast<tcflag_t>(IXON | IXOFF | ICRNL | INLCR | IGNCR | ISTRIP);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    // Preserve typing during startup only. A picker or later prompt must not inherit queued input.
    // 仅首次提示符保留启动期间的输入，选择器和后续提示符不能接收排队的按键。
    if (pending == Pending::Discard) {
        while (tcflush(STDIN_FILENO, TCIFLUSH) < 0) {
            if (errno != EINTR) return;
        }
    }
    // Install signal handlers before entering raw mode so early signals restore the terminal.
    // 在进入原始模式前先安装信号处理器，确保任意时刻收到信号都能恢复终端。
    g_terminal_signals.original = mode->original;
    g_terminal_signals.raw = raw;
    g_terminal_signals.resumed = 0;
    g_terminal_signals.tstp_installed = 0;
    g_terminal_signals.active = 1;
    install_signal(SIGTERM, g_terminal_signals.prev_term);
    install_signal(SIGHUP, g_terminal_signals.prev_hup);
    install_signal(SIGQUIT, g_terminal_signals.prev_quit);
    install_signal(SIGTSTP, g_terminal_signals.prev_tstp, &g_terminal_signals.tstp_installed);
    install_signal(SIGCONT, g_terminal_signals.prev_cont);
    while (tcsetattr(STDIN_FILENO, TCSANOW, &raw) < 0) {
        if (errno != EINTR) {
            g_terminal_signals.active = 0;
            restore_signal(SIGCONT, g_terminal_signals.prev_cont);
            restore_signal(SIGTSTP, g_terminal_signals.prev_tstp);
            restore_signal(SIGQUIT, g_terminal_signals.prev_quit);
            restore_signal(SIGHUP, g_terminal_signals.prev_hup);
            restore_signal(SIGTERM, g_terminal_signals.prev_term);
            return;
        }
    }
    mode_ = std::move(mode);
    write(paste_enable);
}

TerminalInput::~TerminalInput() {
    if (!mode_) return;
    g_terminal_signals.active = 0;
    restore_signal(SIGCONT, g_terminal_signals.prev_cont);
    restore_signal(SIGTSTP, g_terminal_signals.prev_tstp);
    restore_signal(SIGQUIT, g_terminal_signals.prev_quit);
    restore_signal(SIGHUP, g_terminal_signals.prev_hup);
    restore_signal(SIGTERM, g_terminal_signals.prev_term);
    // Do not let queued keystrokes cross between the prompt, picker and approval dialogs.
    // 避免输入框、选择器和批准对话框之间串入排队的按键。
    write(paste_disable);
    // Flush after restoring canonical mode to clear macOS PENDIN without waiting for output.
    // 恢复规范模式后清空输入，清除 macOS 的 PENDIN 标志且不阻塞等待输出。
    while (tcsetattr(STDIN_FILENO, TCSANOW, &mode_->original) < 0 && errno == EINTR) {}
    while (tcflush(STDIN_FILENO, TCIFLUSH) < 0 && errno == EINTR) {}
}

void TerminalInput::write(std::string_view bytes) {
    if (!mode_ || bytes.empty()) return;
    while (!bytes.empty()) {
        const auto n = ::write(STDERR_FILENO, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            failed_ = true;
            return;
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
}

std::optional<TerminalInput::Event> TerminalInput::read_event() {
    if (g_terminal_signals.resumed) {
        g_terminal_signals.resumed = 0;
        return Event{Key::Resize};
    }
    const int byte = mode_->read_byte(75);
    if (g_terminal_signals.resumed) {
        g_terminal_signals.resumed = 0;
        return Event{Key::Resize};
    }
    if (byte == timeout) return std::nullopt;
    return mode_->character(byte);
}

} // namespace mint（命名空间结束）
