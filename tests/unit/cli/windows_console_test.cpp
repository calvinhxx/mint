#include "input/input_editor.h"
#include "terminal/console_backend.h"
#include "cli/console.h"
#include "core/cancellation.h"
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

void press(HANDLE input, WORD key, wchar_t text = 0, DWORD modifiers = 0, WORD repeat = 1) {
    INPUT_RECORD record{};
    record.EventType = KEY_EVENT;
    auto& event = record.Event.KeyEvent;
    event.bKeyDown = TRUE;
    event.wRepeatCount = repeat;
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

void interrupts() {
    // Generate console events only inside this test's private console.
    // 只允许在本测试独占的控制台中生成控制事件。
    DWORD owner{};
    check(GetConsoleProcessList(&owner, 1) == 1 && owner == GetCurrentProcessId());
    check(SetConsoleCtrlHandler(nullptr, FALSE));
    for (const auto event : {CTRL_C_EVENT, CTRL_BREAK_EVENT}) {
        console::TurnInterrupt guard;
        check(!guard.cancelled(), "Previous interrupt leaked into the next turn");
        check(GenerateConsoleCtrlEvent(event, 0));
        for (int i = 0; i < 200 && !guard.cancelled(); ++i) Sleep(10);
        check(guard.cancelled(), "Console interrupt did not cancel the active turn");
    }
}

void approvals(HANDLE input, HANDLE output) {
    using console::Approval;
    using Choice = console::ApprovalDecision::Choice;
    const auto line = [&](std::wstring_view text) {
        for (const auto ch : text) press(input, VK_PACKET, ch);
        press(input, VK_RETURN, L'\r');
    };
    const auto decision = [&](Approval kind, std::wstring_view reply) {
        // Preload a valid approval. Only the reply after the preview may take effect.
        // 预填有效批准指令，只有预览后的答复可以生效。
        line(kind == Approval::Command || kind == Approval::LocalCommand || kind == Approval::Job ? L"run" : L"yes");
        bool sent = false;
        auto result = console::confirm_decision(kind, "+++ b/文件.txt\n+changed\n", [&] {
            if (sent) return false;
            DWORD pending{};
            check(GetNumberOfConsoleInputEvents(input, &pending), "Cannot inspect approval input");
            if (!pending) {
                line(reply);
                sent = true;
            }
            return false;
        });
        check(sent, "Queued input authorized the action");
        return result;
    };
    console::enable_approvals();
    check(decision(Approval::Edit, L"").choice == Choice::Deny);
    check(decision(Approval::Edit, L"yes").choice == Choice::AllowOnce);
    check(decision(Approval::Edit, L"f").choice == Choice::AllowFile);
    check(decision(Approval::Edit, L"t").choice == Choice::AllowTurn);
    check(decision(Approval::Edit, L"a").choice == Choice::AllowSession);
    const auto declined = decision(Approval::Edit, L"n  保留原文 ");
    check(declined.choice == Choice::Deny && declined.reason == "保留原文");
    for (auto kind : {Approval::Command, Approval::LocalCommand, Approval::Job}) {
        check(decision(kind, L"").choice == Choice::Deny);
        check(decision(kind, L"yes").choice == Choice::Deny);
        check(decision(kind, L"f").choice == Choice::Deny);
        check(decision(kind, L"run").choice == Choice::AllowOnce);
        check(decision(kind, L"a").choice == Choice::AllowSession);
        const auto refusal = decision(kind, L"n 跳过命令");
        check(refusal.choice == Choice::Deny && refusal.reason == "跳过命令");
    }
    check(decision(Approval::Command, L"t").choice == Choice::AllowTurn);
    check(decision(Approval::LocalCommand, L"t").choice == Choice::AllowOnce);
    check(decision(Approval::Job, L"t").choice == Choice::Deny);
    check(decision(Approval::Undo, L"yes").choice == Choice::Deny);
    check(decision(Approval::Undo, L"undo").choice == Choice::AllowOnce);
    check(decision(Approval::Web, L"a").choice == Choice::AllowSession);
    check(decision(Approval::Search, L"always").choice == Choice::Deny);
    try {
        console::confirm(Approval::Edit, "cancelled", [] { return true; });
        check(false, "Approval ignored cancellation");
    } catch (const Cancelled&) {}

    // A redirected stream must fail preflight and cannot be used to approve an undo.
    // 重定向的流必须无法通过预检，也不能用于批准撤销。
    HANDLE reader{}, writer{};
    check(CreatePipe(&reader, &writer, nullptr, 0));
    const auto redirected = [&](DWORD stream, HANDLE pipe, HANDLE original) {
        check(SetStdHandle(stream, pipe));
        mint::test::expect_error(console::enable_approvals);
        check(!console::confirm(Approval::Undo, "redirected", {}));
        check(!console::confirm(Approval::Command, "redirected", {}));
        check(!console::confirm(Approval::LocalCommand, "redirected", {}));
        check(!console::confirm(Approval::Job, "redirected", {}));
        check(SetStdHandle(stream, original));
    };
    redirected(STD_INPUT_HANDLE, reader, input);
    redirected(STD_ERROR_HANDLE, writer, output);
    CloseHandle(reader);
    CloseHandle(writer);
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
    const mint::test::EnvVar no_color("NO_COLOR");
    {
        console::TerminalOutput output_mode;
        check(!console::supports_color(stderr));
    }
    check(!TerminalInput{}.active(), "Expected line input");
    restored();
    term.set();
    check(TerminalInput::diagnostics().find("Windows console") != std::string::npos, "Console probe failed");
    restored();
    {
        const auto code_page = GetConsoleOutputCP();
        console::TerminalOutput output_mode;
        check(console::supports_color(stderr) && GetConsoleOutputCP() == code_page);
        const auto diff = console::detail::render(stderr, "@@ -1 +1 @@\r\n-old\n+中文\r\n", console::Style::Plain, true);
        check(diff == "\x1b[36m@@ -1 +1 @@\x1b[0m\n\x1b[31m-old\x1b[0m\n\x1b[32m+中文\x1b[0m\n",
              "Diff styles or CRLF handling changed");
        check(console::detail::render(stderr, "\033[2J\rtext") == "?[2J?text");
        no_color.set("1");
        check(!console::supports_color(stderr));
        check(console::detail::render(stderr, "plain", console::Style::Bold) == "plain");
        no_color.set();
    }
    restored();

    InputHistory history;
    {
        TerminalInput terminal;
        check(terminal.active(), "Windows console editor unavailable");
        press(input, VK_PACKET, L'中', 0, 3);
        check(terminal.read().text == "中中中");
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
    approvals(input, output);
    interrupts();
    restored();
    CloseHandle(output);
    CloseHandle(input);
    FreeConsole();
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
