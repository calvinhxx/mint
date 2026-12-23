#include "console_backend.h"
#include "core/cancellation.h"

#include <initializer_list>
#include <stdexcept>

#include <fcntl.h>
#include <io.h>
#include <windows.h>

namespace mint::console {
namespace {

// Check each handle separately. stdin may be a pipe while stderr is a console.
// 分别检查每个句柄。标准输入可能来自管道，标准错误仍可能指向控制台。
HANDLE console_handle(FILE* stream) {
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
} // namespace（匿名命名空间）

void initialize() {
    for (auto* stream : {stdin, stdout, stderr})
        if (!console_handle(stream) && _fileno(stream) >= 0) _setmode(_fileno(stream), _O_BINARY);
}

bool is_terminal(FILE* stream) { return console_handle(stream) != nullptr; }
std::string argument(const wchar_t* value) { return utf8(value); }

void enable_approvals() {
    throw std::runtime_error("--edit and --shell are available on macOS and Linux only.");
}

bool read_secret(std::string_view, const std::function<void(std::string_view)>&) {
    throw std::runtime_error("Keychain setup is unavailable on this platform.");
}

ApprovalDecision confirm_decision(Approval kind, std::string_view preview, const std::function<bool()>& cancelled) {
    if ((kind != Approval::Web && kind != Approval::Search) || !is_terminal(stdin) || !is_terminal(stderr)) return {};
    check_cancelled(cancelled);
    print(stderr, "\n--- Mint web access ---\n");
    print(stderr, preview);
    if (!FlushConsoleInputBuffer(console_handle(stdin))) return {};
    print(stderr, detail::web_prompt(kind));
    std::string line;
    if (!read_input(line)) return {};
    check_cancelled(cancelled);
    return detail::web_decision(line);
}
bool confirm(Approval, std::string_view, const std::function<bool()>&) { return false; }

// Never change the shared console code page. Redirected streams use UTF-8 bytes.
// 保持共享控制台的代码页不变。重定向的流使用 UTF-8 字节。
void print(FILE* stream, std::string_view text) {
    const auto handle = console_handle(stream);
    if (!handle) {
        detail::print_bytes(stream, text);
        return;
    }
    std::unique_lock<std::mutex> lock(detail::stderr_mutex(), std::defer_lock);
    if (stream == stderr) lock.lock();
    const auto bytes = detail::format_output(text, true);
    std::wstring wide(bytes.size(), L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()),
                                      wide.data(), static_cast<int>(wide.size()));
    for (int offset = 0; offset < n;) {
        // Bound each console write without splitting a UTF-16 surrogate pair.
        // 分块写入控制台时，避免拆开 UTF-16 代理对。
        int chunk = n - offset;
        if (chunk > 8192) chunk = IS_HIGH_SURROGATE(wide[static_cast<std::size_t>(offset) + 8191]) ? 8191 : 8192;
        DWORD written = 0;
        if (!WriteConsoleW(handle, wide.data() + offset, static_cast<DWORD>(chunk), &written, nullptr) || !written)
            break;
        offset += static_cast<int>(written);
    }
}

bool supports_color(FILE*) noexcept { return false; }

void print_styled(FILE* stream, Style, std::string_view text) { print(stream, text); }

void print_diff(FILE* stream, std::string_view diff) { print(stream, diff); }

void draw_status(std::string_view) {}

void clear_status() {}
bool can_queue_input() { return false; }
std::optional<std::string> pending_line() { return {}; }

bool read_input(std::string& text) {
    const auto handle = console_handle(stdin);
    if (!handle) return detail::read_bytes(text, false);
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

} // namespace mint::console（命名空间结束）
