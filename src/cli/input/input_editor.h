#pragma once

#include "slash_commands.h"
#include "terminal/terminal_input.h"

#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

using PathCompleter = std::function<std::vector<std::string>(std::string_view query, std::size_t limit)>;

struct Suggestion {
    std::string name;
    std::string argument{};
    std::string description{};
    std::size_t replace_start = 0;
    std::size_t replace_end = 0;
    bool append_space = false;
};

// Input recall is private to the active chat and independent of the model's context.
// 输入历史仅供当前对话回看，独立于模型上下文。
class InputHistory {
public:
    void remember(std::string_view input);
    void load(const std::vector<std::string>& entries);
    std::vector<std::string> snapshot() const;
    void clear();
    std::size_t size() const { return entries_.size(); }
    const std::string& operator[](std::size_t index) const { return entries_[index]; }

private:
    std::deque<std::string> entries_;
    std::size_t bytes_ = 0;
};

class InputEditor {
public:
    enum class Action { Edit, Submit, Discard, Exit, ExternalEditor };

    explicit InputEditor(const InputHistory& history, PathCompleter completer = {})
        : history_(history), position_(history.size()), completer_(std::move(completer)) {}
    Action handle(const TerminalInput::Event& event);
    void recall_at(std::size_t index);
    void set_text(std::string text);
    const std::string& text() const { return text_; }
    std::size_t cursor() const { return cursor_; }
    const auto& suggestions() const { return suggestions_; }
    std::size_t selected() const { return selected_; }
    bool too_long() const { return too_long_; }

private:
    void recall(bool previous);
    void vertical(bool up);
    void change(std::size_t begin, std::size_t end, std::string_view replacement = {});
    void suggest();
    void complete();
    std::size_t line_start() const;
    std::size_t line_end() const;

    const InputHistory& history_;
    std::size_t position_;
    PathCompleter completer_;
    std::string draft_;
    std::size_t draft_cursor_ = 0;
    std::string text_;
    std::size_t cursor_ = 0;
    std::vector<Suggestion> suggestions_;
    std::size_t selected_ = 0;
    bool too_long_ = false;
};

bool read_prompt(std::string_view prefix, const InputHistory& history, std::string& input,
                 bool first, bool full_screen, PathCompleter completer = {},
                 std::function<std::optional<std::string>(std::string_view)> external_editor = {});

} // namespace mint（命名空间结束）
