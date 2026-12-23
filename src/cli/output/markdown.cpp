#include "output/markdown.h"
#include "cli/console.h"

#include <algorithm>
#include <array>

namespace mint {
namespace {

bool is_fence_line(std::string_view line) noexcept {
    std::size_t indent = 0;
    while (indent < line.size() && indent < 3 && line[indent] == ' ') ++indent;
    const auto rest = line.substr(indent);
    return rest.starts_with("```") || rest.starts_with("~~~");
}

bool is_heading_line(std::string_view line) noexcept {
    std::size_t hashes = 0;
    while (hashes < line.size() && hashes < 6 && line[hashes] == '#') ++hashes;
    return hashes > 0 && hashes < line.size() && line[hashes] == ' ';
}

bool is_blockquote_line(std::string_view line) noexcept {
    return line.starts_with("> ") || line == ">";
}

// Color common tokens without consuming any Markdown or changing the copied code.
// 仅给常见标记着色，完整保留 Markdown 和复制出来的代码。
void code_line(FILE* stream, std::string_view line) {
    using console::Style;
    static constexpr std::string_view keywords[] = {
        "auto", "bool", "break", "case", "catch", "class", "const", "constexpr", "continue", "def", "else",
        "enum", "export", "false", "fn", "for", "from", "function", "if", "import", "in", "int", "let",
        "new", "null", "nullptr", "private", "public", "return", "static", "struct", "switch", "throw",
        "true", "try", "using", "var", "void", "while", "yield"
    };
    const auto word = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    };
    std::size_t plain = 0, spans = 0;
    for (std::size_t i = 0; i < line.size() && spans < 128;) {
        const auto begin = i;
        const char c = line[i++];
        auto style = Style::Plain;
        if ((c == '/' && i < line.size() && line[i] == '/') || c == '#') {
            i = line.size();
            style = Style::Dim;
        } else if (c == '"' || c == '\'') {
            while (i < line.size()) {
                const auto next = line[i++];
                if (next == c) break;
                if (next == '\\' && i < line.size()) ++i;
            }
            style = Style::Green;
        } else if (word(c)) {
            while (i < line.size() && word(line[i])) ++i;
            if (c >= '0' && c <= '9') style = Style::Yellow;
            else if (std::ranges::find(keywords, line.substr(begin, i - begin)) != std::end(keywords))
                style = Style::BoldCyan;
        }
        if (style == Style::Plain) continue;
        if (begin > plain) console::print(stream, line.substr(plain, begin - plain));
        console::print_styled(stream, style, line.substr(begin, i - begin));
        plain = i;
        ++spans;
    }
    if (plain < line.size()) console::print(stream, line.substr(plain));
}

bool could_be_styled_prefix(std::string_view buf) noexcept {
    if (buf.empty()) return true;
    const char first = buf.front();
    return first == '#' || first == '`' || first == '~' || first == '>' || first == ' ';
}

} // namespace（匿名命名空间）

void MarkdownWriter::emit_line(FILE* stream, std::string_view line, bool newline) {
    console::Style style = console::Style::Plain;
    if (is_fence_line(line)) {
        style = console::Style::Dim;
        in_code_fence_ = !in_code_fence_;
    } else if (in_code_fence_) {
        code_line(stream, line);
        if (newline) console::print(stream, "\n");
        return;
    } else if (is_heading_line(line)) {
        style = console::Style::BoldCyan;
    } else if (is_blockquote_line(line)) {
        style = console::Style::Dim;
    }
    if (!line.empty()) console::print_styled(stream, style, line);
    if (newline) console::print(stream, "\n");
}

void MarkdownWriter::write(FILE* stream, std::string_view chunk) {
    if (!console::supports_color(stream)) {
        console::print(stream, chunk);
        return;
    }
    std::size_t pos = 0;
    while (pos < chunk.size()) {
        const auto nl = chunk.find('\n', pos);
        const auto part = chunk.substr(pos, nl == chunk.npos ? chunk.size() - pos : nl - pos);
        if (nl != chunk.npos) {
            if (line_decided_plain_) {
                if (!part.empty()) console::print(stream, part);
                console::print(stream, "\n");
                line_decided_plain_ = false;
            } else {
                line_buf_.append(part);
                emit_line(stream, line_buf_, true);
                line_buf_.clear();
            }
            pos = nl + 1;
            continue;
        }
        if (line_decided_plain_) {
            console::print(stream, part);
        } else {
            line_buf_.append(part);
            // Flush plain prose immediately once it cannot turn into a heading, fence, or quote.
            // 一旦确认行首不可能是标题、代码围栏或引用，立即输出正文以保持流式体验。
            if (!in_code_fence_ && !could_be_styled_prefix(line_buf_)) {
                console::print(stream, line_buf_);
                line_buf_.clear();
                line_decided_plain_ = true;
            }
        }
        break;
    }
}

void MarkdownWriter::flush(FILE* stream) {
    if (line_buf_.empty()) {
        line_decided_plain_ = false;
        return;
    }
    if (!console::supports_color(stream)) console::print(stream, line_buf_);
    else emit_line(stream, line_buf_, false);
    line_buf_.clear();
    line_decided_plain_ = false;
}

void MarkdownWriter::reset() {
    in_code_fence_ = false;
    line_decided_plain_ = false;
    line_buf_.clear();
}

} // namespace mint（命名空间结束）
