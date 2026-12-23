#include "terminal_input.h"
#include "cli/console.h"

#include <algorithm>
#include <limits>
#include <utility>
#include <windows.h>

namespace mint {

struct TerminalInput::Mode {
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE output = GetStdHandle(STD_ERROR_HANDLE);
    DWORD original_input{};
    DWORD original_output{};
    wchar_t surrogate{};
};

TerminalInput::Size TerminalInput::size() {
    CONSOLE_SCREEN_BUFFER_INFO screen;
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_ERROR_HANDLE), &screen)) return {};
    const auto& rect = screen.srWindow;
    if (rect.Right < rect.Left || rect.Bottom < rect.Top) return {};
    return {static_cast<std::size_t>(rect.Right - rect.Left + 1),
            static_cast<std::size_t>(rect.Bottom - rect.Top + 1)};
}

TerminalInput::Probe TerminalInput::probe_native(Size screen, Mode* original) {
    // is_terminal already checks both modes. Save them only when opening the editor.
    // is_terminal 已检查两个控制台模式，仅在打开编辑器时保存它们。
    if (original && (!GetConsoleMode(original->input, &original->original_input) ||
                     !GetConsoleMode(original->output, &original->original_output)))
        return {Input::Line, {}, "console settings unavailable"};
    return {Input::Interactive, screen, "Windows console"};
}

TerminalInput::TerminalInput() {
    auto mode = std::make_unique<Mode>();
    const auto status = probe(mode.get());
    if (status.input != Input::Interactive) return;
    previous_ = status.screen;
    if (!SetConsoleMode(mode->output, mode->original_output | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                                     ENABLE_PROCESSED_OUTPUT)) return;
    const DWORD flags = ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_VIRTUAL_TERMINAL_INPUT;
    if (!SetConsoleMode(mode->input, (mode->original_input & ~flags) | ENABLE_WINDOW_INPUT)) {
        SetConsoleMode(mode->output, mode->original_output);
        return;
    }
    mode_ = std::move(mode);
}

TerminalInput::~TerminalInput() {
    if (!mode_) return;
    // Do not let queued keystrokes cross between the prompt, picker and approval dialogs.
    // 避免输入框、选择器和批准对话框之间串入排队的按键。
    FlushConsoleInputBuffer(mode_->input);
    SetConsoleMode(mode_->input, mode_->original_input);
    SetConsoleMode(mode_->output, mode_->original_output);
}

void TerminalInput::write(std::string_view bytes) {
    if (!mode_ || bytes.empty()) return;
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        failed_ = true;
        return;
    }
    const auto length = static_cast<int>(bytes.size());
    std::wstring wide(bytes.size(), L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), length, wide.data(), length);
    if (!n) {
        failed_ = true;
        return;
    }
    // Chunk console writes to stay within legacy Windows conhost buffer limits.
    // 分块写入控制台，避免超过旧版 Windows conhost 的单次缓冲限制。
    constexpr DWORD max_chunk = 8192;
    DWORD offset = 0;
    const auto total = static_cast<DWORD>(n);
    while (offset < total) {
        const DWORD chunk = std::min(max_chunk, total - offset);
        DWORD written = 0;
        if (!WriteConsoleW(mode_->output, wide.data() + offset, chunk, &written, nullptr) || written != chunk) {
            failed_ = true;
            return;
        }
        offset += written;
    }
}

std::optional<TerminalInput::Event> TerminalInput::read_event() {
    const auto wait = WaitForSingleObject(mode_->input, 75);
    if (wait == WAIT_TIMEOUT) return std::nullopt;
    INPUT_RECORD record;
    DWORD count = 0;
    if (wait != WAIT_OBJECT_0 || !ReadConsoleInputW(mode_->input, &record, 1, &count) || !count)
        return Event{Key::Cancel};
    if (record.EventType != KEY_EVENT || !record.Event.KeyEvent.bKeyDown) return std::nullopt;
    const auto& key = record.Event.KeyEvent;
    switch (key.wVirtualKeyCode) {
    case VK_DELETE: return Event{Key::Delete};
    case VK_ESCAPE: return Event{Key::Escape};
    case VK_TAB: return Event{(key.dwControlKeyState & SHIFT_PRESSED) ? Key::BackTab : Key::Tab};
    case VK_RETURN:
        if (key.dwControlKeyState & (SHIFT_PRESSED | LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) return Event{Key::Newline};
        return Event{Key::Enter};
    case VK_UP: return Event{Key::Up};
    case VK_DOWN: return Event{Key::Down};
    case VK_LEFT: return Event{Key::Left};
    case VK_RIGHT: return Event{Key::Right};
    case VK_HOME: return Event{Key::Home};
    case VK_END: return Event{Key::End};
    case VK_PRIOR: return Event{Key::PageUp};
    case VK_NEXT: return Event{Key::PageDown};
    }
    const auto value = key.uChar.UnicodeChar;
    if (!value) return std::nullopt;
    if (value == 26) return Event{Key::Eof};
    if (value < 32 || value == 127) return control(value);
    if (IS_HIGH_SURROGATE(value)) {
        mode_->surrogate = value;
        return std::nullopt;
    }
    const auto high = std::exchange(mode_->surrogate, wchar_t{});
    if (IS_LOW_SURROGATE(value) && !high) return std::nullopt;
    const wchar_t pair[] = {high, value, 0};
    return text_event(console::argument(IS_LOW_SURROGATE(value) ? pair : pair + 1));
}

} // namespace mint（命名空间结束）
