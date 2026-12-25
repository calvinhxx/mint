#include "model_picker.h"
#include "output/catalog.h"
#include "terminal/terminal_input.h"
#include "cli/console.h"
#include "core/text.h"
#include "inference/model_catalog.h"

#include <algorithm>
#include <charconv>
#include <optional>
#include <stdexcept>

namespace mint {
namespace {
using Key = TerminalInput::Key;
using Size = TerminalInput::Size;

// Leave the last column unused. Count non-ASCII code points conservatively as two cells.
// 保留终端最后一列。非 ASCII 码点按两格保守计算。
std::string fit(std::string_view text, std::size_t width, bool tail = false) {
    if (!is_text(text) || unsafe_display(text) || text.find_first_of("\r\n\t") != text.npos) return "?";
    std::size_t cells = 0;
    for (const char byte : text) {
        const auto c = static_cast<unsigned char>(byte);
        if ((c & 0xc0) != 0x80) cells += c < 128 ? 1 : 2;
    }
    if (cells <= width) return std::string(text);
    if (width <= 3) return std::string(width, '.');
    while (cells > width - 3) {
        const auto c = static_cast<unsigned char>(tail ? text.front() : text.back());
        if (tail) text.remove_prefix(1);
        else text.remove_suffix(1);
        if ((c & 0xc0) != 0x80) cells -= c < 128 ? 1 : 2;
    }
    if (!tail) return std::string(text) + "...";
    while (!text.empty() && (text.front() & 0xc0) == 0x80) text.remove_prefix(1);
    return "..." + std::string(text);
}

std::string amount(std::uint64_t rate) {
    auto text = std::to_string(rate / 1000) + "." + std::to_string(1000 + rate % 1000).substr(1);
    while (text.ends_with('0')) text.pop_back();
    if (text.ends_with('.')) text.pop_back();
    return "$" + text;
}

std::string rates(const CatalogEntry& item, std::size_t width) {
    if (!item.price) return "  unpriced";
    const auto& p = *item.price;
    auto text = "  " + amount(p.input) + " in   " + amount(p.output) + " out";
    const auto details = "   " + amount(p.cached) + " cached   " + amount(p.write ? p.write : p.input) + " write";
    if (text.size() + details.size() + 5 <= width) text += details;
    return text + " / 1M";
}

std::string row_label(const ModelPicker::Row& row, std::string_view current, bool focused) {
    std::string label = focused ? "> " : "  ";
    if (row.child) label += "    ";
    else if (row.extra) label += row.expanded ? "▾ " : "▸ ";
    else label += "  ";
    label += row.entry->id;
    if (row.entry->id == current) label += "  * current";
    if (row.extra && !row.expanded) label += "  +" + std::to_string(row.extra);
    return label;
}

// Keep the cursor in the search line between draws so the picker owns only its inline area.
// 每次绘制后将光标放回搜索行，选择器只占用自己的内联区域。
class View {
public:
    explicit View(TerminalInput& terminal) : terminal_(terminal) {}
    ~View() {
        if (!drawn_) return;
        try { terminal_.write("\r\x1b[1A\x1b[J"); } catch (...) {}
    }
    void draw(const SearchPicker& picker, std::string_view title, std::string_view hint, Size size, std::size_t page) {
        const auto width = size.columns - 1;
        const auto& rows = picker.rows();
        const auto cursor = picker.cursor();
        // Center jumps and keep a row below the cursor for a newly expanded snapshot.
        // 大跨度跳转后居中显示，并在光标下方留一行展示刚展开的快照。
        if (!drawn_ || cursor < top_ || cursor >= top_ + page)
            top_ = cursor > page / 2 ? cursor - page / 2 : 0;
        if (page > 2 && cursor == top_ && top_) --top_;
        if (page > 2 && cursor == top_ + page - 1) ++top_;
        top_ = std::min(top_, rows.size() > page ? rows.size() - page : 0);
        std::string out = drawn_ ? "\r\x1b[1A" : "\r";
        std::size_t lines = 0;
        const auto line = [&](std::string_view value, const char* style = "") {
            if (lines++) out += "\r\n";
            out += "\x1b[2K";
            if (color_) out += style;
            out += fit(value, width);
            if (color_ && *style) out += "\x1b[0m";
        };
        line("  " + std::string(title) + "   " +
             std::to_string(rows.empty() ? 0 : cursor + 1) + "/" + std::to_string(rows.size()), "\x1b[1;36m");
        line("  Search  ", "\x1b[1m");
        if (rows.empty()) line(picker.flat() ? "  No matching entries" : "  No matching models");
        else for (std::size_t i = top_; i < top_ + page; ++i)
            line(picker.flat() ? (i == cursor ? "> " : "  ") + picker.label(rows[i]) :
                                 row_label(rows[i], picker.current(), i == cursor), i == cursor ? "\x1b[1;7m" : "");
        const auto* item = picker.selected();
        if (picker.flat()) {
            if (!rows.empty() && picker.label(rows[cursor]).size() + 2 > width)
                line("  " + fit(picker.label(rows[cursor]), width - 2, true));
            if (!hint.empty()) line("  " + std::string(hint));
        } else if (item) {
            std::string details = "  " + item->id;
            if (item->capabilities.context_tokens)
                details += "   context " + std::to_string(*item->capabilities.context_tokens);
            if (item->price && item->price->long_threshold)
                details += "   higher rates >" + std::to_string(item->price->long_threshold);
            if (item->capabilities.reasoning.value_or(false)) details += "   reasoning";
            if (item->capabilities.image_input.value_or(false)) details += "   vision";
            if (item->capabilities.tools == ToolSupport::Unknown) details += "   tools unknown";
            if (!item->price_origin.empty()) details += "   " + item->price_origin;
            line(item->id.size() + 2 > width ? "  " + fit(item->id, width - 2, true) : details, "\x1b[36m");
            line(rates(*item, width));
        } else {
            line("  Backspace to edit or Ctrl+U to clear.");
            line("  Use /model NAME for an unlisted ID.");
        }
        const bool adjustable = item && item->capabilities.effort_options &&
                                !item->capabilities.effort_options->levels.empty();
        if (picker.flat()) line("  ↑↓ Move   Enter Select   Esc Cancel", "\x1b[2m");
        else if (width >= 63)
            line(adjustable ? "  ↑↓ Move   ←→ Snapshots   Enter Choose effort   Esc Cancel" :
                              "  ↑↓ Move   ←→ Snapshots   Enter Select   Esc Cancel", "\x1b[2m");
        else line(adjustable ? " ↑↓ Move  ←→ Fold  Enter Effort  Esc Back" :
                               " ↑↓ Move  ←→ Fold  Enter OK  Esc Back", "\x1b[2m");
        out += "\x1b[J\r\x1b[" + std::to_string(lines - 2) + "A\x1b[10C";
        out += fit(picker.query(), width - 10, true);
        terminal_.write(out);
        drawn_ = true;
    }

private:
    TerminalInput& terminal_;
    std::size_t top_ = 0;
    bool drawn_ = false;
    bool color_ = console::supports_color(stderr);
};

std::optional<std::size_t> interactive_pick(TerminalInput& terminal, SearchPicker& picker,
                                             std::string_view title, std::string_view hint = {}) {
    View view(terminal);
    for (;;) {
        const auto size = terminal.size();
        if (!size.usable()) return std::nullopt;
        const auto page = std::min<std::size_t>({10, size.rows - 6,
                                                std::max<std::size_t>(1, picker.rows().size())});
        view.draw(picker, title, hint, size, page);
        auto event = terminal.read();
        switch (event.key) {
        case Key::Interrupt:
        case Key::Escape:
        case Key::Eof:
        case Key::Cancel: return std::nullopt;
        case Key::Enter:
            if (!picker.rows().empty()) return picker.cursor();
            break;
        case Key::Paste:
            std::erase_if(event.text, [](char c) { return c == '\n' || c == '\t'; });
            [[fallthrough]];
        case Key::Text: picker.append(event.text); break;
        case Key::Backspace: picker.backspace(); break;
        case Key::Clear: picker.clear(); break;
        case Key::Up: picker.move(-1); break;
        case Key::Down: picker.move(1); break;
        case Key::Left: picker.expand(false); break;
        case Key::Right: picker.expand(true); break;
        case Key::Home: picker.home(); break;
        case Key::End: picker.end(); break;
        case Key::PageUp: picker.move(-static_cast<int>(page)); break;
        case Key::PageDown: picker.move(static_cast<int>(page)); break;
        default: break;
        }
    }
}

} // namespace（匿名命名空间）

std::optional<std::size_t> pick_history(TerminalInput& terminal, const std::vector<std::string>& labels,
                                         std::string_view query) {
    SearchPicker picker(labels);
    picker.append(query);
    const auto row = interactive_pick(terminal, picker, "Input history", "Enter fills the draft without sending");
    if (!row) return std::nullopt;
    return picker.rows()[*row].group;
}

std::optional<std::size_t> console::choose_menu(std::string_view title, const std::vector<std::string>& labels,
                                                std::size_t initial, std::string_view hint) {
    if (labels.empty()) return std::nullopt;
    {
        TurnInterrupt guard;
        TerminalInput terminal;
        if (terminal.active()) {
            SearchPicker picker(labels, initial);
            const auto row = interactive_pick(terminal, picker, "Select " + std::string(title), hint);
            if (!row) return std::nullopt;
            return picker.rows()[*row].group;
        }
    }
    if (!hint.empty()) print(stderr, std::string(hint) + "\n");
    for (std::size_t i = 0; i < labels.size(); ++i)
        print(stderr, "  " + std::to_string(i + 1) + "  " + labels[i] + "\n");
    print(stderr, "Enter a number or press Enter to cancel.\n" + std::string(title) + "> ");
    std::string line;
    if (!read_input(line)) return std::nullopt;
    const auto first = line.find_first_not_of(" \t\r");
    if (first == line.npos) return std::nullopt;
    line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
    if (line == "0") return std::nullopt;
    std::size_t index = 0;
    const auto result = std::from_chars(line.data(), line.data() + line.size(), index);
    if (result.ec == std::errc{} && result.ptr == line.data() + line.size() && index && index <= labels.size())
        return index - 1;
    std::optional<std::size_t> match;
    for (std::size_t i = 0; i < labels.size(); ++i) {
        if (labels[i] == line) return i;
        if (line == std::string_view(labels[i]).substr(0, labels[i].find_first_of(" \t"))) {
            if (match) throw std::runtime_error("Ambiguous selection. Enter the number instead.");
            match = i;
        }
    }
    if (!match) throw std::runtime_error("Invalid selection.");
    return match;
}

std::string pick_model(const ModelCatalog* catalog, const std::string& current) {
    using console::print;
    ModelSections::Entries choices;
    if (!current.empty()) print(stderr, "Current main model  " + current + "\n");
    if (catalog) {
        if (!catalog->metadata_status.empty()) print(stderr, catalog->metadata_status + "\n");
        ModelSections sections(*catalog);
        print(stderr, sections.summary(*catalog));
        ModelPicker picker(sections.selectable, current);
        if (catalog->fixed_price) print(stderr, fixed_price_notice);
        if (picker.selected()) {
            console::TurnInterrupt guard;
            TerminalInput terminal;
            if (terminal.active()) {
                const auto title = catalog->local_only ? "Offline list (unverified)   " : "Select model   ";
                const auto result = interactive_pick(terminal, picker, title + catalog->provider);
                return result ? picker.rows()[*result].entry->id : std::string{};
            }
        }
        print(stderr, rate_legend);
        for (const auto& row : picker.rows()) {
            choices.push_back(row.entry);
            const auto& entry = *row.entry;
            print(stderr, "  " + std::to_string(choices.size()) + "  " + describe_entry(entry, true) +
                          (row.extra ? "  (+" + std::to_string(row.extra) + " versions)" : "") +
                          (entry.id == current ? "  (current)\n" : "\n"));
        }
        if (choices.empty()) print(stderr, "No selectable models returned. You can still enter a name.\n");
        if (!catalog->local_only && choices.size() < catalog->entries.size())
            print(stderr, "Use /models list for every model ID and snapshot.\n");
    }
    print(stderr, "Enter a number or model name, or press Enter to cancel.\nModel> ");
    std::string line;
    if (!console::read_input(line)) return {};
    const auto first = line.find_first_not_of(" \t\r");
    if (first == line.npos) return {};
    line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
    if (line == "0") return {};
    if (line.find_first_not_of("0123456789") != line.npos) return line;
    std::size_t index = 0;
    const auto result = std::from_chars(line.data(), line.data() + line.size(), index);
    if (result.ec != std::errc{} || !index || index > choices.size())
        throw std::runtime_error("Invalid selection. Model unchanged.");
    return choices[index - 1]->id;
}

} // namespace mint（命名空间结束）
