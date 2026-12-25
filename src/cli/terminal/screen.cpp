#include "cli/console.h"
#include "console_backend.h"
#include "terminal_input.h"
#include "core/text.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace mint {
namespace {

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

// Keep matches in source byte offsets so wrapping and resizing cannot split a search.
// 匹配位置使用原文的字节偏移，换行和窗口缩放都不会截断搜索。
class PageSearch {
public:
    explicit PageSearch(std::string_view text) : text_(text) {}

    bool handle(const TerminalInput::Event& event, std::size_t top) {
        using Key = TerminalInput::Key;
        if (editing_) {
            if (event.key == Key::Escape) {
                editing_ = false;
                query_.clear();
            } else if (event.key == Key::Enter) {
                editing_ = false;
                return true;
            } else if (event.key == Key::Backspace && !query_.empty()) {
                auto end = query_.size() - 1;
                while (end && (query_[end] & 0xc0) == 0x80) --end;
                query_.resize(end);
            } else if (event.key == Key::Clear) {
                query_.clear();
            } else if ((event.key == Key::Text || event.key == Key::Paste) &&
                       event.text.find_first_of("\r\n\t") == event.text.npos &&
                       query_.size() + event.text.size() <= 256) {
                query_ += event.text;
            } else return true;
            match_ = query_.empty() ? text_.npos : text_.find(query_, anchor_);
            if (match_ == text_.npos && !query_.empty()) match_ = text_.find(query_);
            return true;
        }
        if (event.key != Key::Text) return false;
        if (event.text == "/") {
            editing_ = true;
            query_.clear();
            anchor_ = top;
            match_ = text_.npos;
        } else if (!query_.empty() && event.text == "n") {
            match_ = text_.find(query_, match_ == text_.npos ? 0 : match_ + query_.size());
            if (match_ == text_.npos) match_ = text_.find(query_);
        } else if (!query_.empty() && event.text == "N") {
            match_ = text_.rfind(query_, match_ ? match_ - 1 : text_.npos);
            if (match_ == text_.npos) match_ = text_.rfind(query_);
        } else return false;
        return true;
    }

    std::size_t center(const std::vector<std::string_view>& lines, std::size_t span, std::size_t offset) const {
        if (match_ == text_.npos) return offset;
        const auto row = std::upper_bound(lines.begin(), lines.end(), match_,
            [&](std::size_t pos, std::string_view line) { return pos < start(line); });
        const auto distance = static_cast<std::size_t>(row - lines.begin());
        return distance - std::min(distance, span / 2 + 1);
    }

    std::size_t start(std::string_view line) const {
        return static_cast<std::size_t>(line.data() - text_.data());
    }

    void append(std::string& out, std::string_view line) const {
        const auto begin = start(line);
        if (match_ == text_.npos || match_ >= begin + line.size() || match_ + query_.size() <= begin) {
            out += line;
            return;
        }
        const auto left = std::max(match_, begin) - begin;
        const auto right = std::min(match_ + query_.size() - begin, line.size());
        out += line.substr(0, left);
        out += "\033[7m";
        out += line.substr(left, right - left);
        out += "\033[27m";
        out += line.substr(right);
    }

    std::string hint(std::size_t width) const {
        const auto query = std::string(console::detail::tail(query_, width > 30 ? width - 30 : 8));
        if (editing_) return "Find  " + query + (query.empty() || match_ != text_.npos ? "  Enter accept" : "  No matches");
        if (query.empty()) return "↑↓  PgUp/Dn  Esc close  / find";
        return (match_ == text_.npos ? "No matches  " : "n/N next  ") + query + "  / find  Esc close";
    }

private:
    std::string_view text_;
    std::string query_;
    std::size_t anchor_{};
    std::size_t match_ = std::string_view::npos;
    bool editing_{};
};

} // namespace（匿名命名空间）

ChatScreen::ChatScreen(bool enabled) {
    if (!enabled) return;
    if (const auto issue = TerminalInput::screen_issue(); !issue.empty()) {
        console::print(stderr, "Full screen unavailable (" + std::string(issue) + "). Using standard terminal input.\n");
        return;
    }
    rows_ = TerminalInput::size().rows;
    active_ = console::detail::write_frame("\033[?1049h\033[2J\033[3;" + std::to_string(rows_) + "r\033[3;1H");
}

ChatScreen::~ChatScreen() {
    if (active_) console::detail::write_frame("\033[0m\033[r\033[?25h\033[?1049l");
}

void ChatScreen::frame(std::string_view title, std::string_view status) {
    input_.clear();
    activity_.clear();
    controls_.clear();
    if (!active_) return;
    const auto size = TerminalInput::size();
    if (!size.usable()) return;
    rows_ = size.rows;
    status_ = status;
    auto out = "\033[3;" + std::to_string(rows_) + "r\033[H\033[2K\033[1;36m" +
               clip(title, size.columns - 1) + "\033[0m\033[2;1H\033[2K\033[2m" +
               clip(status, size.columns - 1) + "\033[0m";
    console::detail::write_frame(out + position(rows_) + "\033[2K");
}

void ChatScreen::activity(std::string_view text) {
    if (!active_) return;
    activity_ = text;
    draw_activity();
}

void ChatScreen::refresh_input(std::size_t queued, bool paused, bool steering) {
    std::string controls;
    if (paused) controls = "Pause requested · /go · /cancel  ";
    if (queued) controls += "Queued " + std::to_string(queued) + "  ";
    if (steering) controls += "Guidance pending  ";
    auto draft = console::detail::pending_draft();
    if (input_ == draft && controls_ == controls) return;
    controls_ = std::move(controls);
    for (auto& ch : draft) if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
    input_ = clean_output(draft);
    if (active_) draw_activity();
    else console::detail::preview_input(input_);
}

void ChatScreen::draw_activity() {
    const auto size = TerminalInput::size();
    if (!size.usable()) return;
    const auto line = input_.empty() ? clip(controls_ + activity_ + "  ·  " + status_, size.columns - 1)
                                     : "Input  " + std::string(console::detail::tail(input_, size.columns - 9));
    console::detail::write_frame("\033" "7\033[2;1H\033[2K\033[36m" +
                                 line + "\033[0m\033" "8");
}

bool ChatScreen::page(std::string_view title, std::string_view text, bool diff) const {
    if (!active_ || text.empty()) return false;
    console::TurnInterrupt guard;
    TerminalInput terminal;
    if (!terminal.active()) return false;
    auto safe = clean_output(text);
    for (auto& c : safe) if (c == '\r' || c == '\t') c = ' ';
    if (safe.empty()) return false;
    PageSearch search(safe);
    std::size_t offset = 0, columns = 0;
    std::vector<std::string_view> lines;
    using Key = TerminalInput::Key;
    for (;;) {
        const auto size = terminal.size();
        if (!size.usable()) break;
        if (columns != size.columns) {
            columns = size.columns;
            lines = wrap(safe, columns - 1);
            offset = search.center(lines, size.rows - 4, offset);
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
            search.append(out, line);
            out += "\033[0m";
        }
        const auto counter = std::to_string(offset + 1) + "/" + std::to_string(lines.size()) + "  ";
        out += position(size.rows) + "\033[2m" + clip(counter + search.hint(columns - counter.size()), columns - 1) +
               "\033[0m";
        terminal.write(out);
        const auto ev = terminal.read();
        if (ev.key == Key::Interrupt || ev.key == Key::Cancel || ev.key == Key::Eof) break;
        if (search.handle(ev, search.start(lines[offset]))) {
            offset = search.center(lines, span, offset);
            continue;
        }
        if (ev.key == Key::Up && offset) --offset;
        if (ev.key == Key::Down) ++offset;
        if (ev.key == Key::PageUp) offset -= std::min(offset, span);
        if (ev.key == Key::PageDown) offset += span;
        if (ev.key == Key::Home) offset = 0;
        if (ev.key == Key::End) offset = last;
        if (ev.key == Key::Escape || ev.key == Key::Enter || (ev.key == Key::Text && ev.text == "q")) break;
    }
    terminal.write("\033[3;1H\033[J");
    return true;
}

} // namespace mint（命名空间结束）
