#include "input_editor.h"
#include "model_picker.h"
#include "cli/console.h"
#include "core/text.h"

#include <algorithm>
#include <optional>
#include <stdexcept>

namespace mint {
namespace {
using console::print;
using Action = InputEditor::Action;
constexpr std::string_view prompt = "mint> ";

std::optional<std::string_view> recall_query(std::string_view text) {
    if (text.find('\n') != text.npos) return {};
    const auto [name, argument] = split_command(text);
    if (name != "/recall") return {};
    return argument;
}

std::vector<std::string> history_labels(const InputHistory& history) {
    std::vector<std::string> labels;
    labels.reserve(history.size());
    for (auto i = history.size(); i; --i) {
        auto line = truncate_utf8(history[i - 1], 512);
        for (auto& ch : line)
            if (ch == '\n' || ch == '\t') ch = ' ';
        labels.push_back(std::move(line));
    }
    return labels;
}

// Older terminals can continue a question with a trailing backslash.
// 在不支持按键交互的终端中，行末的反斜杠可用于继续输入。
bool line_prompt(std::string_view prefix, std::string& input) {
    print(stderr, prefix);
    print(stderr, prompt);
    input.clear();
    std::string line;
    while (console::read_input(line)) {
        if (line.size() > console::max_input - input.size()) throw std::runtime_error("Input exceeds 1 MiB");
        const bool more = line.ends_with('\\');
        if (more) line.back() = '\n';
        input += line;
        if (!more) return true;
        print(stderr, " ...> ");
    }
    return false;
}

// Keep complete UTF-8 characters on each row, leaving the last column free for the cursor.
// 每行只显示完整的 UTF-8 字符，保留末列放置光标。
std::size_t row_bytes(std::string_view text, std::size_t width) {
    std::size_t i = 0;
    while (i < text.size() && text[i] != '\n') {
        const auto ch = static_cast<unsigned char>(text[i]);
        const std::size_t cells = ch == '\t' ? 4 : ch < 128 ? 1 : 2;
        if (cells > width) break;
        width -= cells;
        i += ch < 128 ? 1 : ch < 224 ? 2 : ch < 240 ? 3 : 4;
    }
    return i;
}

std::string display_text(std::string_view text) {
    std::string output;
    for (const char ch : text) {
        if (ch == '\t') output += "    ";
        else output += ch;
    }
    return output;
}

struct Window {
    std::deque<std::string_view> lines;
    std::size_t cursor_row = 0;
    std::size_t cursor_byte = 0;

    Window(const InputEditor& editor, std::size_t width, std::size_t height) {
        std::string_view rest(editor.text());
        std::size_t offset = 0;
        for (;;) {
            const auto n = row_bytes(rest, width);
            const bool newline = n < rest.size() && rest[n] == '\n';
            const bool last = n == rest.size();
            lines.push_back(rest.substr(0, n));
            if (lines.size() > height) {
                lines.pop_front();
                if (cursor_row) --cursor_row;
            }
            if (editor.cursor() >= offset && (editor.cursor() < offset + n ||
                ((last || newline) && editor.cursor() == offset + n))) {
                cursor_row = lines.size() - 1;
                cursor_byte = editor.cursor() - offset;
            }
            if (last || (editor.cursor() < offset && lines.size() == height && cursor_row < height / 2)) break;
            const auto skip = n + static_cast<std::size_t>(newline);
            rest.remove_prefix(skip);
            offset += skip;
        }
    }
};

std::string up(std::size_t rows) {
    return rows ? "\x1b[" + std::to_string(rows) + "A" : "";
}

std::string right(std::size_t columns) {
    return columns ? "\x1b[" + std::to_string(columns) + "C" : "";
}

class PromptView {
public:
    PromptView(TerminalInput& terminal, std::string_view prefix) : terminal_(terminal) {
        print(stderr, prefix);
        if (prefix.size() > 18 || prefix.find_first_not_of(" -_+[]0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ")
                                     != prefix.npos) print(stderr, "\n");
        else margin_ += prefix.size();
        print(stderr, prompt);
    }

    void search_history(InputEditor& editor, const InputHistory& history, std::string_view query) {
        // Reuse the raw terminal session and return to the original prompt after the menu closes.
        // 复用当前终端的原始模式，菜单关闭后返回原输入框。
        terminal_.write("\r" + up(row_) + right(margin_) + "\x1b[J\r\n");
        row_ = 0;
        const auto index = pick_history(terminal_, history_labels(history), query);
        if (index) editor.recall_at(history.size() - 1 - *index);
        terminal_.write("\r" + up(1));
    }

    void draw(const InputEditor& editor, Action action) {
        const auto size = terminal_.size();
        std::string frame = "\r" + up(row_) + right(margin_) + "\x1b[J";
        if (action == Action::Discard || action == Action::Exit) {
            if (action == Action::Discard) frame += "^C";
            terminal_.write(frame + "\r\n");
            return;
        }
        if (!size.usable()) {
            row_ = 0;
            if (size.columns > margin_ + 8) terminal_.write(frame + "Resize");
            return;
        }
        const auto width = size.columns - margin_ - 1;
        const auto& matches = editor.suggestions();
        const auto count = action == Action::Edit && !editor.too_long() ?
            std::min<std::size_t>({5, matches.size(), size.rows - 3}) : 0;
        const auto extra = count ? count + 1 : static_cast<std::size_t>(editor.too_long());
        const Window window(editor, width, std::min<std::size_t>(20, size.rows - extra - 1));
        std::size_t last = 0;
        for (const auto line : window.lines) {
            if (last++) frame += "\r\n ...> ";
            frame += display_text(line);
        }
        if (action == Action::Submit) {
            terminal_.write(frame + "\r\n");
            return;
        }
        if (editor.too_long()) frame += "\r\nInput exceeds 1 MiB. Edit rejected.";
        if (count) {
            const auto first = editor.selected() < count ? 0 : editor.selected() + 1 - count;
            for (std::size_t i = first; i < first + count; ++i) {
                const bool active = i == editor.selected();
                std::string label = active ? "> " : "  ";
                label += matches[i].name;
                if (!matches[i].argument.empty()) {
                    label += ' ';
                    label += matches[i].argument;
                }
                label.resize(std::max<std::size_t>(label.size() + 1, 20), ' ');
                label += matches[i].description;
                frame += "\r\n";
                if (active && color_) frame += "\x1b[1;36m";
                frame += label.substr(0, row_bytes(label, size.columns - 1));
                if (active && color_) frame += "\x1b[0m";
            }
            frame += "\r\n  Tab complete   Esc close   " + std::to_string(editor.selected() + 1) +
                     "/" + std::to_string(matches.size());
        }
        row_ = window.cursor_row;
        // Repaint the prefix up to the cursor so the terminal resolves Unicode cell widths.
        // 重绘光标前的文本，由终端计算 Unicode 字符实际占用的列数。
        frame += "\r" + up(last - 1 + extra - row_) + right(row_ ? 6 : margin_);
        frame += display_text(window.lines[row_].substr(0, window.cursor_byte));
        terminal_.write(frame);
    }

private:
    TerminalInput& terminal_;
    std::size_t margin_ = prompt.size();
    std::size_t row_ = 0;
    bool color_ = console::supports_color(stderr);
};
} // namespace（匿名命名空间）

bool read_prompt(std::string_view prefix, const InputHistory& history, std::string& input,
                 bool first, bool full_screen, PathCompleter completer,
                 std::function<std::optional<std::string>(std::string_view)> external_editor) {
    std::optional<console::TurnInterrupt> guard(std::in_place);
    std::optional<TerminalInput> terminal(std::in_place, first ? TerminalInput::Pending::KeepFirstPrompt
                                                              : TerminalInput::Pending::Discard);
    if (first && !full_screen) {
        print(stderr, terminal->active() ?
            "/ commands   @ files   Tab complete   Ctrl+R history   Ctrl+G editor   Ctrl+O newline   Enter send\n\n" :
            "End a line with \\ to continue writing.\n\n");
    }
    if (!terminal->active()) {
        terminal.reset();
        guard.reset();
        while (line_prompt(prefix, input)) {
            const auto query = recall_query(input);
            if (!query) return true;
            const auto labels = history_labels(history);
            SearchPicker picker(labels);
            picker.append(*query);
            if (picker.rows().empty()) print(stderr, "No matching input.\n");
            else print(stderr, "Previous input (not sent)\n" +
                       history[history.size() - 1 - picker.rows().front().group] + "\n");
        }
        return false;
    }
    std::optional<PromptView> view(std::in_place, *terminal, prefix);
    InputEditor editor(history, std::move(completer));
    for (;;) {
        const auto event = terminal->read();
        const auto size = terminal->size();
        using Key = TerminalInput::Key;
        if (!size.usable() && event.key != Key::Resize &&
            event.key != Key::Cancel && event.key != Key::Interrupt && event.key != Key::Eof) continue;
        const auto action = editor.handle(event);
        if (action == Action::ExternalEditor) {
            if (!external_editor) {
                view.reset();
                terminal.reset();
                print(stderr, "\nExternal editor is unavailable.\n");
                terminal.emplace();
                if (!terminal->active()) {
                    input = editor.text();
                    return true;
                }
                view.emplace(*terminal, prefix);
                view->draw(editor, Action::Edit);
                continue;
            }
            // Leave raw mode and suspend Ctrl+C handling while the external editor owns the terminal.
            // 外部编辑器接管终端期间退出原始模式并暂停 Ctrl+C 处理。
            const std::string current = editor.text();
            view.reset();
            terminal.reset();
            guard.reset();
            std::optional<std::string> updated;
            try {
                updated = external_editor(current);
            } catch (const std::exception& error) {
                print(stderr, std::string("\nmint: ") + error.what() + "\n");
            }
            guard.emplace();
            terminal.emplace();
            if (updated) editor.set_text(std::move(*updated));
            if (!terminal->active()) {
                input = editor.text();
                return true;
            }
            view.emplace(*terminal, prefix);
            view->draw(editor, Action::Edit);
            continue;
        }
        const auto query = action == Action::Submit ? recall_query(editor.text()) : std::nullopt;
        if (query || event.key == Key::HistorySearch) {
            if (!history.size()) {
                if (!query) continue;
                view->draw(editor, Action::Submit);
                print(stderr, "No previous input.\n");
                input.clear();
                return true;
            }
            const std::string filter(query.value_or(""));
            if (query) editor.handle({Key::Clear});
            view->search_history(editor, history, filter);
            view->draw(editor, Action::Edit);
            continue;
        }
        view->draw(editor, action);
        if (action == Action::Edit) continue;
        input = action == Action::Submit ? editor.text() : std::string{};
        return action != Action::Exit;
    }
}

} // namespace mint（命名空间结束）
