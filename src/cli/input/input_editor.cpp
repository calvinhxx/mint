#include "input_editor.h"
#include "cli/console.h"
#include "core/text.h"

namespace mint {
namespace {
using Key = TerminalInput::Key;

std::size_t previous_char(std::string_view text, std::size_t pos) {
    if (pos) --pos;
    while (pos && (text[pos] & 0xc0) == 0x80) --pos;
    return pos;
}

std::size_t next_char(std::string_view text, std::size_t pos) {
    if (pos < text.size()) ++pos;
    while (pos < text.size() && (text[pos] & 0xc0) == 0x80) ++pos;
    return pos;
}
} // namespace（匿名命名空间）

void InputHistory::remember(std::string_view input) {
    if (split_command(input).verb == "/connect") return;
    constexpr std::size_t max_entries = 500;
    constexpr std::size_t max_bytes = 2 * 1024 * 1024;
    if (input.size() > console::max_input || input.find_first_not_of(" \t\r\n") == input.npos ||
        (!entries_.empty() && entries_.back() == input) || input.find('\r') != input.npos ||
        !is_text(input) || unsafe_display(input)) return;
    entries_.emplace_back(input);
    bytes_ += input.size();
    while (entries_.size() > max_entries || bytes_ > max_bytes) {
        bytes_ -= entries_.front().size();
        entries_.pop_front();
    }
}

void InputHistory::load(const std::vector<std::string>& entries) {
    clear();
    for (const auto& entry : entries) remember(entry);
}

std::vector<std::string> InputHistory::snapshot() const {
    return {entries_.begin(), entries_.end()};
}

void InputHistory::clear() {
    entries_.clear();
    bytes_ = 0;
}

void InputEditor::recall(bool previous) {
    if (previous) {
        if (position_) recall_at(position_ - 1);
    } else {
        if (position_ == history_.size()) return;
        if (position_ + 1 < history_.size()) return recall_at(position_ + 1);
        position_ = history_.size();
        text_ = draft_;
        cursor_ = draft_cursor_;
        suggestions_.clear();
    }
}

void InputEditor::recall_at(std::size_t index) {
    if (index >= history_.size()) return;
    if (position_ == history_.size()) {
        draft_ = text_;
        draft_cursor_ = cursor_;
    }
    position_ = index;
    text_ = history_[index];
    cursor_ = text_.size();
    suggestions_.clear();
    too_long_ = false;
}

void InputEditor::set_text(std::string text) {
    text_ = std::move(text);
    cursor_ = text_.size();
    suggestions_.clear();
    selected_ = 0;
    too_long_ = false;
}

std::size_t InputEditor::line_start() const {
    const auto last = cursor_ ? text_.rfind('\n', cursor_ - 1) : std::string::npos;
    return last == std::string::npos ? 0 : last + 1;
}

std::size_t InputEditor::line_end() const {
    const auto next = text_.find('\n', cursor_);
    return next == std::string::npos ? text_.size() : next;
}

void InputEditor::vertical(bool up) {
    if (!suggestions_.empty()) {
        const auto count = suggestions_.size();
        selected_ = (selected_ + (up ? count - 1 : 1)) % count;
        return;
    }
    const auto start = line_start();
    const auto end = line_end();
    if (up ? !start : end == text_.size()) return recall(up);
    // Count complete UTF-8 characters when moving between logical lines.
    // 在逻辑行间移动时按完整的 UTF-8 字符计算列位置。
    std::size_t column = 0;
    for (auto pos = start; pos < cursor_; pos = next_char(text_, pos)) ++column;
    cursor_ = up ? start - 1 : end + 1;
    if (up) cursor_ = line_start();
    const auto stop = line_end();
    while (column && cursor_ < stop) {
        cursor_ = next_char(text_, cursor_);
        --column;
    }
}

void InputEditor::suggest() {
    suggestions_.clear();
    selected_ = 0;
    const auto start = text_.find_first_not_of(" \t");
    if (cursor_ == text_.size() && start != text_.npos && text_[start] == '/') {
        const auto prefix = std::string_view(text_).substr(start);
        const bool subcommand = prefix.find(' ') != prefix.npos;
        for (const auto& item : slash_commands()) {
            if (subcommand != (item.name.find(' ') != item.name.npos)) continue;
            if (item.name.starts_with(prefix)) {
                suggestions_.push_back({std::string(item.name), std::string(item.argument),
                                        std::string(item.description), start, text_.size(),
                                        !item.argument.empty()});
            }
        }
        // Enter on an exact match must not select a longer prefix, regardless of registry order.
        // 输入完整命令后按回车，不能因注册顺序而误选更长的前缀匹配项。
        for (std::size_t i = 0; i < suggestions_.size(); ++i) {
            if (suggestions_[i].name != prefix) continue;
            if (suggestions_.size() == 1 && suggestions_[i].argument.empty()) suggestions_.clear();
            else selected_ = i;
            break;
        }
        return;
    }
    if (!completer_) return;
    // Offer fuzzy @file completions for the token immediately before the cursor.
    // 为光标前的 @file 片段提供模糊路径补全。
    auto token_start = cursor_;
    while (token_start > 0 && text_[token_start - 1] != ' ' &&
           text_[token_start - 1] != '\t' && text_[token_start - 1] != '\n') {
        --token_start;
    }
    if (token_start >= cursor_ || text_[token_start] != '@') return;
    const auto query = std::string_view(text_).substr(token_start + 1, cursor_ - token_start - 1);
    const auto matches = completer_(query, 8);
    suggestions_.reserve(matches.size());
    for (const auto& path : matches) {
        // Use an explicit relative path for extensionless root files. Bare @names denote prose.
        // 根目录下无扩展名的文件使用显式相对路径，保留普通 @称呼 的文本语义。
        const auto prefix = path.find_first_of("./") == path.npos ? "@./" : "@";
        suggestions_.push_back({prefix + path, {}, "file", token_start, cursor_, true});
    }
    if (suggestions_.size() == 1 &&
        suggestions_.front().name == std::string_view(text_).substr(token_start, cursor_ - token_start)) {
        suggestions_.clear();
    }
}

void InputEditor::change(std::size_t begin, std::size_t end, std::string_view replacement) {
    if (replacement.size() > console::max_input - (text_.size() - (end - begin))) {
        too_long_ = true;
        return;
    }
    text_.replace(begin, end - begin, replacement);
    cursor_ = begin + replacement.size();
    suggest();
}

void InputEditor::complete() {
    const auto item = suggestions_[selected_];
    auto completed = item.name;
    if (item.append_space) completed += ' ';
    change(item.replace_start, item.replace_end, completed);
    suggestions_.clear();
}

InputEditor::Action InputEditor::handle(const TerminalInput::Event& event) {
    too_long_ = false;
    switch (event.key) {
    case Key::Cancel: return Action::Exit;
    case Key::Interrupt: return Action::Discard;
    case Key::Eof:
        if (text_.empty()) return Action::Exit;
        [[fallthrough]];
    case Key::Delete: change(cursor_, next_char(text_, cursor_)); break;
    case Key::Backspace: change(previous_char(text_, cursor_), cursor_); break;
    case Key::DeleteWord: {
        auto pos = cursor_;
        const auto space = [&](std::size_t i) { return std::string_view(" \t\n").find(text_[i]) != text_.npos; };
        while (pos && space(pos - 1)) --pos;
        while (pos && !space(pos - 1)) pos = previous_char(text_, pos);
        change(pos, cursor_);
        break;
    }
    case Key::Clear: change(0, text_.size()); break;
    case Key::KillEnd: {
        const auto end = line_end();
        change(cursor_, end == cursor_ ? next_char(text_, end) : end);
        break;
    }
    case Key::Enter:
        if (cursor_ && cursor_ == text_.size() && text_.back() == '\\') change(cursor_ - 1, cursor_, "\n");
        else if (!suggestions_.empty() &&
                 suggestions_[selected_].name !=
                     std::string_view(text_).substr(suggestions_[selected_].replace_start,
                                                    suggestions_[selected_].replace_end - suggestions_[selected_].replace_start)) complete();
        else return Action::Submit;
        break;
    case Key::Newline: change(cursor_, cursor_, "\n"); break;
    case Key::Paste:
    case Key::Text:
        if (event.text.find('\r') == event.text.npos && is_text(event.text) && !unsafe_display(event.text))
            change(cursor_, cursor_, event.text);
        break;
    case Key::TooLong: too_long_ = true; break;
    case Key::Up: vertical(true); break;
    case Key::Down: vertical(false); break;
    case Key::HistoryPrev: recall(true); break;
    case Key::HistoryNext: recall(false); break;
    case Key::Tab: {
        if (suggestions_.empty()) suggest();
        if (!suggestions_.empty()) {
            complete();
            break;
        }
        const auto start = text_.find_first_not_of(" \t");
        if (start == text_.npos || text_[start] != '/' || text_.find('\n') != text_.npos) {
            change(cursor_, cursor_, "\t");
        } else if (cursor_ == text_.size()) {
            // Tab after a complete parent command opens its subcommands.
            // 在完整的父命令后按 Tab 展开子命令。
            const auto prefix = std::string_view(text_).substr(start);
            for (const auto& item : slash_commands()) {
                if (item.name.starts_with(prefix) && item.name.substr(prefix.size()).starts_with(' ')) {
                    change(cursor_, cursor_, " ");
                    break;
                }
            }
        }
        break;
    }
    case Key::BackTab: if (!suggestions_.empty()) vertical(true); break;
    case Key::Escape: suggestions_.clear(); break;
    case Key::Home: cursor_ = line_start(); suggestions_.clear(); break;
    case Key::End: cursor_ = line_end(); suggestions_.clear(); break;
    case Key::Left: cursor_ = previous_char(text_, cursor_); suggestions_.clear(); break;
    case Key::Right: cursor_ = next_char(text_, cursor_); suggestions_.clear(); break;
    case Key::ExternalEditor: return Action::ExternalEditor;
    case Key::PageUp:
    case Key::PageDown:
    case Key::HistorySearch:
    case Key::Resize:
    case Key::Ignore: break;
    }
    return Action::Edit;
}

} // namespace mint（命名空间结束）
