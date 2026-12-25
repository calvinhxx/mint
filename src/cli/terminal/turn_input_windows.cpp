#include "console_backend.h"
#include "core/text.h"

#include <algorithm>
#include <array>
#include <mutex>

#include <windows.h>

namespace mint::console {
namespace {

// Match the POSIX turn input limit, reserving one byte for Enter.
// 与 POSIX 执行中输入的长度限制保持一致，为回车预留一个字节。
constexpr std::size_t max_line = 8191;

bool ready(HANDLE input, DWORD& count) {
    DWORD mode{};
    CONSOLE_SCREEN_BUFFER_INFO screen{};
    return GetConsoleMode(input, &mode) && (mode & ENABLE_LINE_INPUT) &&
           GetConsoleScreenBufferInfo(GetStdHandle(STD_ERROR_HANDLE), &screen) &&
           GetNumberOfConsoleInputEvents(input, &count);
}

struct PendingLine {
    HANDLE input{};
    std::array<INPUT_RECORD, 512> records{};
    DWORD next = 0, end = 0;
    std::wstring text;
    bool overflow = false;
    bool unread = false;

    void clear() noexcept {
        text.clear();
        overflow = false;
    }

    void reset(HANDLE handle = nullptr) noexcept {
        clear();
        input = handle;
        next = end = 0;
        unread = false;
    }

    std::string utf8() const {
        if (text.empty() || overflow) return {};
        std::string bytes(std::min(max_line, text.size() * 3), '\0');
        const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                                          bytes.data(), static_cast<int>(bytes.size()), nullptr, nullptr);
        if (!n) return {};
        bytes.resize(static_cast<std::size_t>(n));
        if (unsafe_display(bytes)) return {};
        return bytes;
    }

    std::optional<std::string> key(const KEY_EVENT_RECORD& event) {
        const auto code = event.wVirtualKeyCode;
        const auto ch = event.uChar.UnicodeChar;
        const auto repeats = event.wRepeatCount;
        if (!event.bKeyDown || !repeats) return {};
        if (ch == 3 || ch == 4 || ch == 26) {
            clear();
            next = end;
            return "/cancel";
        }
        if (code == VK_RETURN || ch == '\r' || ch == '\n') {
            auto line = utf8();
            clear();
            return line;
        }
        if (code == VK_ESCAPE || ch == 27 || ch == 21) {
            clear();
        } else if (code == VK_BACK || ch == '\b' || ch == 127) {
            for (WORD i = 0; i < repeats && !text.empty(); ++i) {
                const bool low = IS_LOW_SURROGATE(text.back());
                text.pop_back();
                if (low && !text.empty() && IS_HIGH_SURROGATE(text.back())) text.pop_back();
            }
        } else if (ch && !overflow) {
            // Discard the entire oversized submission, including any command-like suffix.
            // 整行丢弃超长输入，避免将末尾的命令片段当作独立指令执行。
            if (repeats > max_line - text.size()) {
                text.clear();
                overflow = true;
            } else text.append(repeats, ch);
        }
        return {};
    }

    std::optional<std::string> consume() {
        while (next < end) {
            const auto& record = records[next++];
            if (record.EventType != KEY_EVENT) continue;
            if (auto line = key(record.Event.KeyEvent)) return line;
        }
        return {};
    }
};

// Only the turn owner reads keys. The renderer can request a copy of the draft on another thread.
// 只有当前轮次的所属线程读取按键，渲染线程可获取输入草稿的副本。
PendingLine pending;
std::mutex pending_mutex;

} // namespace（匿名命名空间）

bool can_queue_input() {
    DWORD count{};
    return ready(GetStdHandle(STD_INPUT_HANDLE), count);
}

std::optional<std::string> pending_line() {
    const std::lock_guard lock(pending_mutex);
    const auto input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD count{};
    if (!ready(input, count)) {
        pending.reset();
        return {};
    }
    if (input != pending.input) pending.reset(input);
    pending.unread = count != 0;
    if (auto line = pending.consume()) return line;

    // Consume at most one batch per poll. Reading console records avoids blocking for a full line.
    // 每次轮询最多消费一批事件，按控制台事件读取以免阻塞等待整行输入。
    if (!count) return {};
    const auto batch = std::min(count, static_cast<DWORD>(pending.records.size()));
    pending.next = 0;
    if (!ReadConsoleInputW(input, pending.records.data(), batch, &pending.end)) {
        pending.reset();
        return {};
    }
    pending.unread = count > pending.end;
    if (auto line = pending.consume()) return line;
    // An empty submission lets TurnInput continue its bounded poll when more records are ready.
    // 尚有事件时返回空行，让 TurnInput 在轮询次数上限内继续处理。
    if (pending.unread) return std::string{};
    return {};
}

void detail::reset_pending_line() noexcept {
    const std::lock_guard lock(pending_mutex);
    // A turn can end midway through a large paste. Never promote its unread suffix to the next prompt.
    // 一轮任务可能在大段粘贴尚未处理完时结束，绝不能把未读后缀提交给下一轮输入框。
    DWORD count{};
    if (pending.unread && pending.input == GetStdHandle(STD_INPUT_HANDLE) && ready(pending.input, count) && count)
        FlushConsoleInputBuffer(pending.input);
    pending.reset();
}

std::string detail::pending_draft() {
    const std::lock_guard lock(pending_mutex);
    return pending.utf8();
}

} // namespace mint::console（命名空间结束）
