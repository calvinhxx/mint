#include "input/turn_input.h"
#include "terminal/console_backend.h"
#include "support/check.h"

#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

namespace {
using mint::test::check;
namespace console = mint::console;

HANDLE attach(DWORD stream, const wchar_t* name) {
    const auto handle = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
    check(handle != INVALID_HANDLE_VALUE && SetStdHandle(stream, handle));
    return handle;
}

void send(HANDLE input, std::wstring_view text, WORD repeat = 1) {
    std::vector<INPUT_RECORD> records;
    for (const auto c : text) {
        INPUT_RECORD record{};
        record.EventType = KEY_EVENT;
        auto& key = record.Event.KeyEvent;
        key.bKeyDown = TRUE;
        key.wRepeatCount = repeat;
        key.wVirtualKeyCode = c == L'\r' ? VK_RETURN : VK_PACKET;
        key.uChar.UnicodeChar = c;
        records.push_back(record);
        key.bKeyDown = FALSE;
        records.push_back(record);
    }
    DWORD written{};
    check(WriteConsoleInputW(input, records.data(), static_cast<DWORD>(records.size()), &written) &&
          written == records.size());
}

void line_editing(HANDLE input) {
    console::TurnInterrupt turn;
    check(!console::pending_line());
    send(input, L"/queue 你好🙂");
    check(!console::pending_line(), "A partial line was submitted");
    check(console::detail::pending_draft() == "/queue 你好🙂");
    send(input, L"\b");
    send(input, L"x", 3);
    send(input, L"\b", 2);
    send(input, L"🌱\r/steer 指引\r");
    check(console::pending_line() == "/queue 你好x🌱", "Backspace split a surrogate pair");
    check(console::detail::pending_draft().empty());
    check(console::pending_line() == "/steer 指引");
    check(!console::pending_line());
    send(input, L"/cancel\x1b/queue kept\r");
    check(console::pending_line() == "/queue kept");

    // An invalid or oversized submission cannot become a valid control by dropping its prefix.
    // 非法或过长的输入不能通过丢弃前缀变为有效控制命令。
    send(input, L"z", 65535);
    send(input, L"/cancel\r/queue \u202ehidden\r");
    check(console::pending_line() == "");
    check(console::pending_line() == "");
    send(input, L"中", 3000);
    send(input, L"\r");
    check(console::pending_line() == "");
    send(input, L"\xd800\r/queue next\r");
    check(console::pending_line() == "");
    check(console::pending_line() == "/queue next");
}

void control_flow(HANDLE input) {
    std::deque<std::string> pending;
    console::TurnInterrupt turn;
    mint::TurnInput inbox(pending);
    send(input, L"/queue discarded\r/drop\r/pause\r/go\r/steer 中文\r/queue !not-a-prompt\r");
    std::thread worker([&] { inbox.poll(true); });
    worker.join();
    check(!inbox.pending_guidance(), "A worker took ownership of the console");
    check(!inbox.poll(true) && pending.empty());
    check(inbox.take_guidance() == "中文");
    inbox.before_action();
    send(input, L"/queue " + std::wstring(900, L'a') + L"尾\r");
    check(!inbox.poll(true));
    check(pending.size() == 1 && pending.front() == std::string(900, 'a') + "尾");
    send(input, L"/cancel\r");
    check(inbox.poll(true));
}

void worker_controls(HANDLE input) {
    console::TurnInterrupt turn;
    mint::TaskBoard tasks;
    std::deque<std::string> pending;
    mint::TurnInput inbox(pending, nullptr, &tasks);
    check(inbox.task_status().find("No subagent tasks") != std::string::npos);
    tasks.claim(1, "parser", "private parser question");
    tasks.claim(2, "tests", "private test question");
    tasks.claim(3, "review", "private review question");
    check(tasks.finish(3, mint::TaskState::Completed, 2, 4));
    send(input, L"/queue follow-up\r/tasks\r/cancel 0\r/cancel -1\r/cancel 1x\r/cancel 01\r/cancel 3\r"
                L"/cancel 1 2\r/cancel 18446744073709551616\r/cancel parser\r/cancel  \r");
    check(!inbox.poll(true) && !tasks.is_cancelled(1) && !tasks.is_cancelled(2) && !tasks.is_cancelled(3));
    const auto status = inbox.task_status();
    check(status.find("#1  parser  running") != status.npos && status.find("private") == status.npos);
    check(status.find("#3  review  completed  requests=2  calls=4") != status.npos);
    send(input, L"/cancel 2\r/tasks\r");
    check(!inbox.poll(true) && !tasks.is_cancelled(1) && tasks.is_cancelled(2));
    check(inbox.task_status().find("#2  tests  cancelling") != status.npos);
    check(tasks.finish(2, mint::TaskState::Cancelled, 1, 0));
    check(inbox.task_status().find("#2  tests  cancelled  requests=1  calls=0") != status.npos);
    check(pending.size() == 1 && pending.front() == "follow-up");
    send(input, L"/cancel\r");
    check(inbox.poll(true), "Cancelling one worker disabled whole-turn cancellation");
}

void boundaries(HANDLE input, HANDLE output, DWORD cooked) {
    {
        console::TurnInterrupt turn;
        send(input, L"/queue unfinished");
        check(!console::pending_line());
    }
    {
        console::TurnInterrupt interrupted;
        check(console::detail::pending_draft().empty());
        // Simulate interruption partway through a paste spanning multiple input batches.
        // 模拟跨多批的粘贴尚未处理完时任务已中断。
        send(input, std::wstring(600, L'x') + L"\r/queue stale\r");
        check(console::pending_line() == "");
    }
    console::TurnInterrupt fresh;
    check(console::detail::pending_draft().empty());
    send(input, L"/go\r");
    check(console::pending_line() == "/go", "A paste crossed the turn boundary");
    send(input, L"/queue stale");
    check(!console::pending_line());
    bool replied = false;
    send(input, L"yes\r");
    const auto decision = console::confirm_decision(console::Approval::Edit, "+example\n", [&] {
        DWORD count{};
        check(GetNumberOfConsoleInputEvents(input, &count));
        if (!count && !replied) {
            send(input, L"n\r");
            replied = true;
        }
        return false;
    });
    check(replied && decision.choice == console::ApprovalDecision::Choice::Deny);
    send(input, L"/drop\r");
    check(console::pending_line() == "/drop", "Draft crossed an approval boundary");

    // Raw prompt input and redirected streams must remain untouched.
    // 不得消费提示符原始输入或重定向流中的数据。
    check(SetConsoleMode(input, cooked & ~static_cast<DWORD>(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT)));
    send(input, L"/go\r");
    check(!console::can_queue_input() && !console::pending_line());
    check(SetConsoleMode(input, cooked));
    check(console::pending_line() == "/go");
    HANDLE reader{}, writer{};
    check(CreatePipe(&reader, &writer, nullptr, 0));
    check(SetStdHandle(STD_INPUT_HANDLE, reader));
    check(!console::can_queue_input() && !console::pending_line());
    check(SetStdHandle(STD_INPUT_HANDLE, input));
    check(SetStdHandle(STD_ERROR_HANDLE, writer));
    check(!console::can_queue_input() && !console::pending_line());
    check(SetStdHandle(STD_ERROR_HANDLE, output));
    CloseHandle(reader);
    CloseHandle(writer);
}
} // namespace（匿名命名空间）

int main() try {
    // Inject test input only into a private console owned by this process.
    // 只向本进程独占的控制台注入测试按键。
    FreeConsole();
    check(AllocConsole() != 0);
    DWORD owner{};
    check(GetConsoleProcessList(&owner, 1) == 1 && owner == GetCurrentProcessId());
    const auto input = attach(STD_INPUT_HANDLE, L"CONIN$");
    const auto output = attach(STD_ERROR_HANDLE, L"CONOUT$");
    const DWORD cooked = ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT;
    check(SetConsoleMode(input, cooked) && FlushConsoleInputBuffer(input));
    check(console::can_queue_input());
    line_editing(input);
    control_flow(input);
    worker_controls(input);
    boundaries(input, output, cooked);
    DWORD mode{};
    check(GetConsoleMode(input, &mode) && mode == cooked);
    CloseHandle(output);
    CloseHandle(input);
    FreeConsole();
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
