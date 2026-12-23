#include "cli/console.h"
#include "console_backend.h"
#include "terminal_input.h"
#include "core/text.h"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <vector>

namespace mint {
namespace {

void frame_bytes(std::string_view bytes) {
    const std::lock_guard lock(console::detail::stderr_mutex());
    std::fwrite(bytes.data(), 1, bytes.size(), stderr);
    std::fflush(stderr);
}

// The terminal interprets only our own control sequences. Count non-ASCII glyphs conservatively.
// 终端只解释自身产生的控制序列，非 ASCII 字符按保守宽度计算。
std::size_t fit(std::string_view text, std::size_t width) {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        const auto cells = c < 128 ? 1u : 2u;
        if (cells > width) break;
        width -= cells;
        i += c < 128 ? 1u : c < 224 ? 2u : c < 240 ? 3u : 4u;
    }
    return std::min(i, text.size());
}

std::string clip(std::string_view raw, std::size_t columns) {
    auto safe = clean_output(raw);
    for (auto& c : safe) if (c == '\n' || c == '\t' || c == '\r') c = ' ';
    safe.resize(fit(safe, columns));
    return safe;
}

std::string position(std::size_t row) { return "\033[" + std::to_string(row) + ";1H"; }

std::vector<std::string_view> wrap(std::string_view text, std::size_t width) {
    std::vector<std::string_view> rows;
    while (!text.empty()) {
        auto line = text.substr(0, text.find('\n'));
        text.remove_prefix(std::min(line.size() + 1, text.size()));
        do {
            const auto n = fit(line, width);
            rows.push_back(line.substr(0, n));
            line.remove_prefix(n);
        } while (!line.empty());
    }
    return rows;
}

} // namespace（匿名命名空间）

ChatScreen::ChatScreen(bool enabled) {
    if (!enabled) return;
    const auto size = TerminalInput::size();
    if (!console::supports_color(stderr) || !console::is_terminal(stdout) ||
        !console::can_queue_input() || !size.usable() || size.rows < 14) {
        console::print(stderr, "Full screen unavailable. Using standard terminal input.\n");
        return;
    }
    active_ = true;
    rows_ = size.rows;
    frame_bytes("\033[?1049h\033[2J\033[3;" + std::to_string(rows_) + "r\033[3;1H");
}

ChatScreen::~ChatScreen() {
    if (active_) frame_bytes("\033[0m\033[r\033[?25h\033[?1049l");
}

void ChatScreen::frame(std::string_view title, std::string_view status) {
    if (!active_) return;
    const auto size = TerminalInput::size();
    if (!size.usable()) return;
    rows_ = size.rows;
    status_ = status;
    auto out = "\033[3;" + std::to_string(rows_) + "r\033[H\033[2K\033[1;36m" +
               clip(title, size.columns - 1) + "\033[0m\033[2;1H\033[2K\033[2m" +
               clip(status, size.columns - 1) + "\033[0m";
    frame_bytes(out + position(rows_) + "\033[2K");
}

void ChatScreen::activity(std::string_view text) {
    if (!active_) return;
    const auto size = TerminalInput::size();
    if (!size.usable()) return;
    frame_bytes("\0337\033[2;1H\033[2K\033[36m" +
                clip(std::string(text) + "  ·  " + status_, size.columns - 1) + "\033[0m\0338");
}

bool ChatScreen::page(std::string_view title, std::string_view text, bool diff) const {
    if (!active_ || text.empty()) return false;
    console::TurnInterrupt guard;
    TerminalInput terminal;
    if (!terminal.active()) return false;
    auto safe = clean_output(text);
    for (auto& c : safe) if (c == '\r' || c == '\t') c = ' ';
    std::size_t offset = 0, columns = 0;
    std::vector<std::string_view> lines;
    using Key = TerminalInput::Key;
    for (;;) {
        const auto size = terminal.size();
        if (!size.usable()) break;
        if (columns != size.columns) {
            columns = size.columns;
            lines = wrap(safe, columns - 1);
        }
        const auto span = size.rows - 4;
        const auto last = lines.size() > span ? lines.size() - span : 0;
        offset = std::min(offset, last);
        std::string out = "\033[3;1H\033[J\033[1;36m" + clip(title, columns - 1) + "\033[0m";
        for (std::size_t i = offset; i < std::min(offset + span, lines.size()); ++i) {
            out += position(i - offset + 4);
            const auto line = lines[i];
            if (diff && line.starts_with('+')) out += "\033[32m";
            if (diff && line.starts_with('-')) out += "\033[31m";
            if (diff && line.starts_with("@@")) out += "\033[36m";
            out += line;
            out += "\033[0m";
        }
        out += position(size.rows) + "\033[2m" + clip(std::to_string(offset + 1) + "/" +
            std::to_string(lines.size()) + "  ↑↓  PgUp/Dn  Esc close", columns - 1) + "\033[0m";
        terminal.write(out);
        const auto ev = terminal.read();
        if (ev.key == Key::Up && offset) --offset;
        if (ev.key == Key::Down) ++offset;
        if (ev.key == Key::PageUp) offset -= std::min(offset, span);
        if (ev.key == Key::PageDown) offset += span;
        if (ev.key == Key::Home) offset = 0;
        if (ev.key == Key::End) offset = last;
        if (ev.key == Key::Escape || ev.key == Key::Interrupt || ev.key == Key::Cancel ||
            ev.key == Key::Enter || ev.key == Key::Eof || (ev.key == Key::Text && ev.text == "q")) break;
    }
    terminal.write("\033[3;1H\033[J");
    return true;
}

} // namespace mint（命名空间结束）
