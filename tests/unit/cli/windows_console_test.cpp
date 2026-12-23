#include "input/input_editor.h"
#include "support/check.h"
#include "support/environment.h"

#include <cstdio>
#include <string_view>
#include <windows.h>

namespace {
using namespace mint;
using mint::test::check;

HANDLE attach(DWORD stream, const wchar_t* name) {
    const HANDLE handle = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, 0, nullptr);
    check(handle != INVALID_HANDLE_VALUE && SetStdHandle(stream, handle), "Cannot attach console stream");
    return handle;
}

DWORD mode(HANDLE handle) {
    DWORD result = 0;
    check(GetConsoleMode(handle, &result) != 0, "Cannot read console mode");
    return result;
}

void press(HANDLE input, WORD key, wchar_t text = 0, DWORD modifiers = 0) {
    INPUT_RECORD record{};
    record.EventType = KEY_EVENT;
    auto& event = record.Event.KeyEvent;
    event.bKeyDown = TRUE;
    event.wRepeatCount = 1;
    event.wVirtualKeyCode = key;
    event.uChar.UnicodeChar = text;
    event.dwControlKeyState = modifiers;
    DWORD written = 0;
    check(WriteConsoleInputW(input, &record, 1, &written) && written == 1, "Cannot enqueue key");
}

std::string submit(TerminalInput& terminal, const InputHistory& history) {
    InputEditor editor(history);
    for (;;) {
        const auto action = editor.handle(terminal.read());
        if (action == InputEditor::Action::Submit) return editor.text();
        check(action == InputEditor::Action::Edit, "Unexpected prompt cancellation");
    }
}
} // namespace（匿名命名空间）

int main() try {
    // Use a private console even when CTest redirects all streams. Never inject keys into the caller's console.
    // 即使 CTest 重定向了所有流，也要使用独立控制台，绝不向调用方的控制台注入按键。
    FreeConsole();
    check(AllocConsole() != 0, "Cannot allocate private console");
    const auto input = attach(STD_INPUT_HANDLE, L"CONIN$");
    const auto output = attach(STD_ERROR_HANDLE, L"CONOUT$");
    const auto cooked = mode(input) | ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT;
    const auto plain = mode(output) & ~static_cast<DWORD>(ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    check(SetConsoleMode(input, cooked) && SetConsoleMode(output, plain), "Cannot prepare console");
    const auto restored = [&] {
        check(mode(input) == cooked && mode(output) == plain, "Console modes were not restored");
    };

    const mint::test::EnvVar term("TERM", "dumb");
    check(!TerminalInput{}.active(), "Expected line input");
    restored();
    term.set();
    check(TerminalInput::diagnostics().find("Windows console") != std::string::npos, "Console probe failed");
    restored();

    InputHistory history;
    {
        TerminalInput terminal;
        check(terminal.active(), "Windows console editor unavailable");
        check(!(mode(input) & (ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT)) &&
              (mode(output) & ENABLE_VIRTUAL_TERMINAL_PROCESSING), "Wrong editor modes");
        terminal.write("mint> ");
        for (wchar_t ch : std::wstring_view(L"/mo")) press(input, VK_PACKET, ch);
        press(input, VK_DOWN);
        press(input, VK_TAB, L'\t');
        press(input, VK_RETURN, L'\r');
        check(submit(terminal, history) == "/models", "Command selection failed");
        // This key must not leak into a subsequent editor.
        // 本次输入框中排队的按键不得进入下一个输入框。
        press(input, VK_PACKET, L'x');
    }
    restored();

    history.remember("draft");
    {
        TerminalInput terminal;
        check(terminal.active(), "Cannot reopen editor");
        press(input, VK_ESCAPE);
        check(terminal.read().key == TerminalInput::Key::Escape, "Queued key escaped the first editor");
        press(input, VK_UP);
        press(input, VK_RETURN, L'\r', SHIFT_PRESSED);
        for (wchar_t ch : std::wstring_view(L"中🙂")) press(input, VK_PACKET, ch);
        press(input, VK_LEFT);
        press(input, VK_PACKET, L'!');
        press(input, VK_RETURN, L'\r');
        check(submit(terminal, history) == "draft\n中!🙂", "History or UTF-16 editing failed");
        press(input, 'D', 4, LEFT_CTRL_PRESSED);
        check(terminal.read().key == TerminalInput::Key::Eof, "Ctrl+D not recognized");
    }
    restored();
    CloseHandle(output);
    CloseHandle(input);
    FreeConsole();
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
