#include "console_backend.h"
#include "core/cancellation.h"

#include <atomic>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <fcntl.h>
#include <io.h>
#include <windows.h>

namespace mint::console {
namespace {

// Windows calls this handler on another thread. Keep accepting interrupts until cleanup finishes.
// Windows 从另一线程调用此处理函数，直到资源清理完成都应继续接收中断。
std::atomic_flag interrupted{};
std::mutex interrupt_mutex;
int guard_depth = 0;
bool handler_registered = false;
BOOL WINAPI interrupt(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    interrupted.test_and_set(std::memory_order_relaxed);
    return TRUE;
}

// Check each handle separately. stdin may be a pipe while stderr is a console.
// 分别检查每个句柄。标准输入可能来自管道，标准错误仍可能指向控制台。
HANDLE console_handle(FILE* stream) {
    if (stream != stdin && stream != stdout && stream != stderr) return nullptr;
    const auto handle = GetStdHandle(stream == stdin ? STD_INPUT_HANDLE :
                                     stream == stdout ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    DWORD mode;
    return GetConsoleMode(handle, &mode) ? handle : nullptr;
}

std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    std::string result(text.size() * 3, '\0');
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                                     static_cast<int>(text.size()), result.data(),
                                     static_cast<int>(result.size()), nullptr, nullptr);
    if (!n) throw std::runtime_error("Cannot convert Windows input to UTF-8");
    result.resize(static_cast<std::size_t>(n));
    return result;
}

// Never change the shared console code page. Redirected streams use UTF-8 bytes.
// 保持共享控制台的代码页不变。重定向的流使用 UTF-8 字节。
bool write_console(HANDLE handle, std::string_view text) {
    if (!handle || text.empty()) return handle != nullptr;
    std::string crlf;
    if (text.find('\n') != text.npos) {
        crlf.reserve(text.size());
        for (const char ch : text) {
            if (ch == '\n' && !crlf.ends_with('\r')) crlf += '\r';
            crlf += ch;
        }
        text = crlf;
    }
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return false;
    const auto bytes = text;
    std::wstring wide(bytes.size(), L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()),
                                      wide.data(), static_cast<int>(wide.size()));
    if (!n) return false;
    for (int offset = 0; offset < n;) {
        // Bound each console write without splitting a UTF-16 surrogate pair.
        // 分块写入控制台时，避免拆开 UTF-16 代理对。
        int chunk = n - offset;
        if (chunk > 8192) chunk = IS_HIGH_SURROGATE(wide[static_cast<std::size_t>(offset) + 8191]) ? 8191 : 8192;
        DWORD written = 0;
        if (!WriteConsoleW(handle, wide.data() + offset, static_cast<DWORD>(chunk), &written, nullptr) || !written)
            return false;
        offset += static_cast<int>(written);
    }
    return true;
}

bool color_allowed() noexcept {
    wchar_t term[5]{};
    if (GetEnvironmentVariableW(L"NO_COLOR", nullptr, 0) > 1) return false;
    return GetEnvironmentVariableW(L"TERM", term, 5) != 4 || std::wstring_view(term) != L"dumb";
}

constexpr DWORD vt_flags = ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;

// A partial command is a transient annotation at the cursor, separate from the streamed answer.
// 未提交的指令只作为光标处的临时标注，不混入流式回答。
std::string input_preview;

void draw_preview(HANDLE output) {
    if (input_preview.empty()) return;
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (!GetConsoleScreenBufferInfo(output, &info)) return;
    const auto space = info.srWindow.Right - info.dwCursorPosition.X;
    if (space < 10) return;
    const auto text = detail::tail(input_preview, static_cast<std::size_t>(space - 5));
    write_console(output, "\033" "7\033[2m  > " + std::string(text) + "\033[0m\033" "8");
}

void reset_input() noexcept {
    detail::reset_pending_line();
    const std::lock_guard lock(detail::stderr_mutex());
    if (input_preview.empty()) return;
    input_preview.clear();
    DWORD written{};
    WriteConsoleW(console_handle(stderr), L"\033[K", 3, &written, nullptr);
}

bool read_console_line(HANDLE handle, std::string& text) {
    text.clear();
    // A long line may span several reads. Convert only after joining UTF-16 chunks.
    // 长行可能需要多次读取，先拼接 UTF-16 片段再转码。
    std::wstring line;
    do {
        wchar_t buffer[2048];
        DWORD n = 0;
        if (!ReadConsoleW(handle, buffer, 2048, &n, nullptr) || !n) return false;
        line.append(buffer, n);
        if (line.size() > max_input) throw std::runtime_error("Input exceeds 1 MiB");
    } while (line.back() != L'\n');
    if (line.front() == L'\x1a') return false;
    line.pop_back();
    if (line.ends_with(L'\r')) line.pop_back();
    text = utf8(line);
    if (text.size() > max_input) throw std::runtime_error("Input exceeds 1 MiB");
    return true;
}

// GetConsoleMode alone accepts both handle types. Check the input queue and screen separately.
// GetConsoleMode 同时接受输入与输出句柄，需分别检查输入队列和屏幕缓冲区。
bool approval_console(HANDLE input, HANDLE output) {
    DWORD mode{}, pending{};
    CONSOLE_SCREEN_BUFFER_INFO screen{};
    return GetConsoleMode(input, &mode) && (mode & ENABLE_LINE_INPUT) &&
           GetNumberOfConsoleInputEvents(input, &pending) && GetConsoleScreenBufferInfo(output, &screen);
}
} // namespace（匿名命名空间）

TurnInterrupt::TurnInterrupt() {
    reset_input();
    const std::lock_guard lock(interrupt_mutex);
    if (guard_depth == 0) {
        interrupted.clear(std::memory_order_relaxed);
        handler_registered = SetConsoleCtrlHandler(interrupt, TRUE) != 0;
        // Detached clients can still cancel through the server protocol.
        // 无控制台的客户端仍可通过服务协议取消。
        if (!handler_registered && GetConsoleCP()) throw std::runtime_error("Cannot handle Ctrl+C");
    }
    ++guard_depth;
    active_ = true;
}

TurnInterrupt::~TurnInterrupt() {
    reset_input();
    if (!active_) return;
    const std::lock_guard lock(interrupt_mutex);
    if (--guard_depth == 0 && handler_registered) {
        SetConsoleCtrlHandler(interrupt, FALSE);
        handler_registered = false;
    }
}

bool TurnInterrupt::cancelled() noexcept { return interrupted.test(std::memory_order_relaxed); }

void initialize() {
    for (auto* stream : {stdin, stdout, stderr})
        if (!console_handle(stream) && _fileno(stream) >= 0) _setmode(_fileno(stream), _O_BINARY);
}

bool is_terminal(FILE* stream) { return console_handle(stream) != nullptr; }
std::string argument(const wchar_t* value) { return utf8(value); }

void enable_approvals() {
    if (!approval_console(GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE)))
        throw std::runtime_error("Approvals require stdin and stderr on the same terminal.");
}

bool read_secret(std::string_view prompt, const std::function<void(std::string_view)>& consume) {
    // Keep the secret out of the editor, history, command arguments and redirected streams.
    // 密钥不进入编辑器、历史、命令参数或重定向的输入输出流。
    enable_approvals();
    TurnInterrupt interrupt;
    const auto input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD original_mode = 0;
    if (!GetConsoleMode(input, &original_mode))
        throw std::runtime_error("Cannot inspect console input mode.");
    if (!SetConsoleMode(input, original_mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT)))
        throw std::runtime_error("Cannot disable input echo.");
    struct RestoreMode {
        HANDLE handle;
        DWORD mode;
        ~RestoreMode() { SetConsoleMode(handle, mode); }
    } restore{input, original_mode};
    struct WideSecret {
        wchar_t data[4098]{};
        ~WideSecret() { SecureZeroMemory(data, sizeof(data)); }
    } wide;
    print(stderr, prompt);
    DWORD count = 0;
    const BOOL ok = ReadConsoleW(input, wide.data, 4098, &count, nullptr);
    print(stderr, "\n");
    check_cancelled(TurnInterrupt::cancelled);
    if (!ok || !count) return false;
    std::size_t length = static_cast<std::size_t>(count);
    while (length && (wide.data[length - 1] == L'\n' || wide.data[length - 1] == L'\r')) --length;
    if (length == 0) return false;
    if (length > 4096) throw std::runtime_error("Incomplete API key.");
    std::string value = utf8(std::wstring_view(wide.data, length));
    struct ScrubString {
        std::string& text;
        ~ScrubString() {
            if (!text.empty()) SecureZeroMemory(text.data(), text.size());
        }
    } scrub{value};
    consume(value);
    return true;
}

ApprovalDecision confirm_decision(Approval kind, std::string_view preview, const std::function<bool()>& cancelled) {
    reset_input();
    const auto input = GetStdHandle(STD_INPUT_HANDLE);
    const auto output = GetStdHandle(STD_ERROR_HANDLE);
    if (!approval_console(input, output)) return {};
    check_cancelled(cancelled);
    {
        const std::lock_guard lock(detail::stderr_mutex());
        // Discard queued keys after the preview. A partial preview must never authorize a write.
        // 预览显示后清除排队按键，绝不允许根据未完整显示的预览批准写入。
        const auto heading = detail::render(stderr, detail::approval_heading(kind), Style::BoldCyan);
        const auto body = detail::render(stderr, preview, Style::Plain, kind == Approval::Edit);
        if (!write_console(output, heading) || !write_console(output, body) ||
            !FlushConsoleInputBuffer(input) || !write_console(output, detail::approval_prompt(kind)))
            throw std::runtime_error("Cannot display or confirm this action.");
    }
    check_cancelled(cancelled);
    std::string line;
    const bool received = read_console_line(input, line);
    check_cancelled(cancelled);
    return received ? detail::approval_decision(kind, line) : ApprovalDecision{};
}

TerminalOutput::TerminalOutput() {
    if (!color_allowed()) return;
    std::size_t count = 0;
    for (auto* stream : {stderr, stdout}) {
        const auto handle = console_handle(stream);
        DWORD mode{};
        if (handle && GetConsoleMode(handle, &mode) && (mode & vt_flags) != vt_flags &&
            SetConsoleMode(handle, mode | vt_flags)) modes_[count++] = {handle, mode};
    }
}

TerminalOutput::~TerminalOutput() {
    for (const auto& saved : modes_)
        if (saved.handle) SetConsoleMode(saved.handle, saved.flags);
}

bool supports_color(FILE* stream) noexcept {
    const auto handle = console_handle(stream);
    DWORD mode{};
    return handle && color_allowed() && GetConsoleMode(handle, &mode) && (mode & vt_flags) == vt_flags;
}

bool detail::write_terminal_unlocked(FILE* stream, std::string_view bytes) {
    const auto handle = console_handle(stream);
    if (input_preview.empty()) return write_console(handle, bytes);
    const auto output = console_handle(stderr);
    write_console(output, "\033[K");
    const bool ok = write_console(handle, bytes);
    draw_preview(output);
    return ok;
}

void detail::preview_input(std::string text) {
    const std::lock_guard lock(stderr_mutex());
    if (text == input_preview) return;
    if (!supports_color(stderr)) {
        input_preview.clear();
        return;
    }
    const auto output = console_handle(stderr);
    if (!input_preview.empty()) write_console(output, "\033[K");
    input_preview = std::move(text);
    draw_preview(output);
}

bool read_input(std::string& text) {
    reset_input();
    const auto handle = console_handle(stdin);
    return handle ? read_console_line(handle, text) : detail::read_bytes(text, false);
}

} // namespace mint::console（命名空间结束）
