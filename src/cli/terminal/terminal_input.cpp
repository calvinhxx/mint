#include "terminal_input.h"
#include "cli/console.h"
#include "core/text.h"

#include <cstdlib>
#include <utility>

namespace mint {
namespace {
constexpr TerminalInput::Size minimum{42, 9};

std::string dimensions(TerminalInput::Size size) {
    return std::to_string(size.columns) + "x" + std::to_string(size.rows);
}
} // namespace（匿名命名空间）

bool TerminalInput::Size::usable() const {
    return columns >= minimum.columns && rows >= minimum.rows;
}

TerminalInput::Probe TerminalInput::probe(Mode* original) {
    if (!console::is_terminal(stdin)) return {Input::Redirected, {}, "stdin is not a terminal"};
    if (!console::is_terminal(stderr)) return {Input::Line, {}, "stderr is not a terminal"};
    const auto* term = std::getenv("TERM");
    if (term && std::string_view(term) == "dumb") return {Input::Line, {}, "TERM=dumb"};
    const auto screen = size();
    if (!screen.columns || !screen.rows) return {Input::Line, {}, "terminal size unavailable"};
    if (!screen.usable()) return {Input::Line, screen, {}};
    return probe_native(screen, original);
}

std::string_view TerminalInput::screen_issue() {
    if (!console::is_terminal(stdin) || !console::is_terminal(stdout) || !console::is_terminal(stderr))
        return "requires terminal stdin, stdout and stderr";
    if (!console::can_queue_input()) return "requires interactive line input";
    if (!console::supports_color(stderr)) return "color or VT output is disabled";
    const auto screen = size();
    if (!screen.usable() || screen.rows < 14) return "need 42x14";
    return {};
}

std::string TerminalInput::diagnostics() {
    const auto result = probe();
    std::string text = "Terminal  ";
    switch (result.input) {
    case Input::Redirected: text += "non-interactive ("; break;
    case Input::Line: text += "line input ("; break;
    case Input::Interactive: text += "interactive ("; break;
    }
    if (result.screen.columns) text += dimensions(result.screen) + ", ";
    if (result.detail.empty()) text += "need " + dimensions(minimum);
    else text += result.detail;
    const auto issue = screen_issue();
    text += ")\nFull screen  ";
    text += issue.empty() ? "available (--tui)" : "unavailable (" + std::string(issue) + ")";
    text += console::can_queue_input() ? "\nTurn controls  available" : "\nTurn controls  unavailable";
    return text;
}

TerminalInput::Event TerminalInput::text_event(std::string text, Key kind) {
    if (text.empty() || !is_text(text) || unsafe_display(text)) return {Key::Ignore};
    return {kind, std::move(text)};
}

TerminalInput::Event TerminalInput::control(int code) {
    switch (code) {
    case 1: return {Key::Home};
    case 3: return {Key::Interrupt};
    case 4: return {Key::Eof};
    case 5: return {Key::End};
    case 7: return {Key::ExternalEditor};
    case 8: case 127: return {Key::Backspace};
    case 9: return {Key::Tab};
    case 10: case 13: return {Key::Enter};
    case 11: return {Key::KillEnd};
    case 14: return {Key::HistoryNext};
    case 15: return {Key::Newline};
    case 16: return {Key::HistoryPrev};
    case 18: return {Key::HistorySearch};
    case 21: return {Key::Clear};
    case 23: return {Key::DeleteWord};
    case 27: return {Key::Escape};
    default: return {Key::Ignore};
    }
}

TerminalInput::Event TerminalInput::read() {
    while (mode_ && !failed_ && !console::TurnInterrupt::cancelled()) {
        const auto current = size();
        if (!current.columns || !current.rows) return {Key::Cancel};
        if (current != previous_) {
            previous_ = current;
            return {Key::Resize};
        }
        auto event = read_event();
        if (event && !console::TurnInterrupt::cancelled()) return std::move(*event);
    }
    return {console::TurnInterrupt::cancelled() ? Key::Interrupt : Key::Cancel};
}

} // namespace mint（命名空间结束）
