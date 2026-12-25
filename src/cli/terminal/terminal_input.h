#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mint {

// Only the current prompt or picker owns the terminal mode. Unsupported terminals keep line input.
// 仅当前输入框或选择器控制终端模式。不支持的终端继续使用行输入。
class TerminalInput {
public:
    struct Size {
        std::size_t columns;
        std::size_t rows;
        bool usable() const;
        bool operator==(const Size&) const = default;
    };
    enum class Key {
        Text, Paste, TooLong, Up, Down, Left, Right, Home, End, PageUp, PageDown,
        Tab, BackTab, Enter, Newline, Escape, Backspace, Delete, Clear, KillEnd, DeleteWord,
        HistoryPrev, HistoryNext, HistorySearch, ExternalEditor, Eof, Interrupt, Cancel, Resize, Ignore
    };
    struct Event {
        Key key;
        std::string text{};
    };

    enum class Pending { Discard, KeepFirstPrompt };
    explicit TerminalInput(Pending pending = Pending::Discard);
    ~TerminalInput();
    TerminalInput(const TerminalInput&) = delete;
    TerminalInput& operator=(const TerminalInput&) = delete;

    // Read-only probe. Only constructing an input session changes terminal settings.
    // 只读探测，只有创建输入会话时才会修改终端设置。
    static std::string diagnostics();
    static std::string_view screen_issue();
    bool active() const { return mode_ != nullptr; }
    static Size size();
    Event read();
    // Trusted terminal frames only. Ordinary output still goes through console::print.
    // 仅用于可信的终端画面。普通输出仍应通过 console::print。
    void write(std::string_view bytes);

private:
    struct Mode;
    enum class Input { Redirected, Line, Interactive };
    struct Probe {
        Input input;
        Size screen;
        std::string_view detail;
    };

    static Probe probe(Mode* original = nullptr);
    static Probe probe_native(Size screen, Mode* original);
    static Event control(int code);
    static Event text_event(std::string text, Key kind = Key::Text);
    std::optional<Event> read_event();

    Size previous_{};
    bool failed_ = false;
    std::unique_ptr<Mode> mode_;
};

} // namespace mint（命名空间结束）
