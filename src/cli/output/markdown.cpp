#include "output/markdown.h"
#include "cli/console.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace mint {
namespace {

// Only ambiguous line starts need another character. Never wait for all of an indented line.
// 只有尚未确定类型的行首才需等待后续字符，不必等到缩进的整行结束。
bool incomplete_prefix(std::string_view text) {
    if (text.size() > 6) return false;
    if (text.empty() || text == ">") return true;
    if (text.front() == '#') return text.find_first_not_of('#') == text.npos;
    const auto indent = text.find_first_not_of(' ');
    if (indent == text.npos) return text.size() <= 3;
    const auto rest = text.substr(indent);
    return indent <= 3 && rest.size() < 3 &&
           (rest.front() == '~' || rest.front() == '`' ||
            rest.front() == '-' || rest.front() == '*' || rest.front() == '_') &&
           rest.find_first_not_of(rest.front()) == rest.npos;
}

bool horizontal_rule(std::string_view text) noexcept {
    const auto indent = text.find_first_not_of(' ');
    if (indent == text.npos || indent > 3) return false;
    auto rest = text.substr(indent);
    while (!rest.empty() && rest.back() == ' ') rest.remove_suffix(1);
    if (rest.size() < 3) return false;
    const char marker = rest.front();
    if (marker != '-' && marker != '*' && marker != '_') return false;
    return rest.find_first_not_of(marker) == rest.npos;
}

char fence_marker(std::string_view text) {
    const auto indent = text.find_first_not_of(' ');
    if (indent > 3) return 0;
    const auto rest = text.substr(indent);
    return rest.starts_with("```") || rest.starts_with("~~~") ? rest.front() : 0;
}

bool heading(std::string_view text) {
    const auto hashes = text.find_first_not_of('#');
    return hashes > 0 && hashes <= 6 && text[hashes] == ' ';
}

std::string fence_language(std::string_view text) {
    const auto indent = text.find_first_not_of(' ');
    if (indent == text.npos || indent > 3) return {};
    auto rest = text.substr(indent);
    const char marker = rest.front();
    const auto after_marker = rest.find_first_not_of(marker);
    if (after_marker == rest.npos) return {};
    rest = rest.substr(after_marker);
    const auto lang_start = rest.find_first_not_of(" \t");
    if (lang_start == rest.npos) return {};
    rest = rest.substr(lang_start);
    const auto lang_end = rest.find_first_of(" \t{,;:");
    std::string lang(rest.substr(0, lang_end));
    std::transform(lang.begin(), lang.end(), lang.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return lang;
}

bool is_hash_comment_language(std::string_view lang) noexcept {
    static constexpr std::string_view langs[] = {
        "python", "py", "sh", "bash", "zsh", "shell", "yaml", "yml", "toml", "cmake",
        "ruby", "rb", "perl", "pl", "r", "makefile", "make", "dockerfile", "ini", "conf",
        "ps1", "powershell"
    };
    return std::ranges::find(langs, lang) != std::end(langs);
}

bool is_non_hash_comment_language(std::string_view lang) noexcept {
    static constexpr std::string_view langs[] = {
        "c", "cpp", "c++", "cc", "cxx", "h", "hpp", "rust", "rs", "js", "javascript",
        "ts", "typescript", "jsx", "tsx", "java", "go", "cs", "csharp", "swift", "kotlin",
        "kt", "zig", "json", "sql", "css", "html", "xml"
    };
    return std::ranges::find(langs, lang) != std::end(langs);
}

// Skip C preprocessor directives and Rust attributes when a code fence has no known language tag.
// 当代码块未指定已知语言标签时，跳过 C 预处理指令和 Rust 属性，不将其误判为注释。
bool is_directive_or_attribute(std::string_view rest) noexcept {
    if (rest.starts_with("#[") || rest.starts_with("#![")) return true;
    static constexpr std::string_view directives[] = {
        "#include", "#define", "#ifdef", "#ifndef", "#if", "#elif", "#else", "#endif", "#pragma", "#error"
    };
    const auto ident = [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
    };
    for (const auto directive : directives) {
        if (rest.starts_with(directive) &&
            (rest.size() == directive.size() || !ident(rest[directive.size()]))) {
            return true;
        }
    }
    return false;
}

} // namespace（匿名命名空间）

// Retain quote and escape state across deltas. Only a possible split keyword or slash needs buffering.
// 在增量片段间保留引号与转义状态，仅需暂存可能被拆开的关键字或斜杠。
void MarkdownWriter::code(FILE* stream, std::string_view text, bool end) {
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
    std::size_t plain = 0;
    for (std::size_t i = 0; i < text.size() && spans_ < 128;) {
        const auto begin = i;
        const char c = text[i++];
        auto style = Style::Plain;
        if (quote_ || c == '"' || c == '\'') {
            if (!quote_) quote_ = c;
            else --i;
            while (i < text.size()) {
                const auto next = text[i++];
                if (escaped_) escaped_ = false;
                else if (next == '\\') escaped_ = true;
                else if (next == quote_) {
                    quote_ = 0;
                    break;
                }
            }
            style = Style::Green;
        } else if (c == '/' && !end && i == text.size()) {
            pending_ = "/";
            text.remove_suffix(1);
            break;
        } else if (c == '#' && hash_comments_ && !fence_lang_known_ && !end && text.size() - begin < 8) {
            // Buffer short '#' prefixes across deltas so split directives like "#include" stay unstyled.
            // 暂存跨增量片段的短 '#' 前缀，避免拆分后的 "#include" 等指令被误着色为注释。
            pending_ = text.substr(begin);
            text.remove_suffix(text.size() - begin);
            break;
        } else if ((c == '/' && i < text.size() && text[i] == '/') ||
                   (c == '#' && hash_comments_ &&
                    (fence_lang_known_ || !is_directive_or_attribute(text.substr(begin))))) {
            i = text.size();
            line_ = Line::Dim;
            style = Style::Dim;
        } else if (word(c)) {
            while (i < text.size() && word(text[i])) ++i;
            const auto token = text.substr(begin, i - begin);
            if (c >= '0' && c <= '9') style = Style::Yellow;
            else if (!end && i == text.size() &&
                     std::ranges::any_of(keywords, [&](auto key) { return key.starts_with(token); })) {
                pending_ = token;
                text.remove_suffix(token.size());
                break;
            } else if (std::ranges::find(keywords, token) != std::end(keywords)) style = Style::BoldCyan;
        }
        if (style == Style::Plain) continue;
        if (begin > plain) console::print(stream, text.substr(plain, begin - plain));
        console::print_styled(stream, style, text.substr(begin, i - begin));
        plain = i;
        ++spans_;
    }
    if (plain < text.size()) console::print(stream, text.substr(plain));
}

// Highlight inline code, bold spans, and list markers while preserving every character verbatim.
// 在原样保留每个字符的前提下，流式高亮行内代码、粗体片段与无序列表标记。
void MarkdownWriter::plain(FILE* stream, std::string_view text, bool end) {
    using console::Style;
    const auto active_style = [&] {
        if (inline_code_) return Style::Cyan;
        if (bold_) return Style::Bold;
        return Style::Plain;
    };
    const auto emit_span = [&](std::string_view part, Style style) {
        if (part.empty()) return;
        if (style == Style::Plain) console::print(stream, part);
        else {
            console::print_styled(stream, style, part);
            ++spans_;
        }
    };

    std::size_t pos = 0;
    if (line_head_) {
        line_head_ = false;
        const auto ws = text.find_first_not_of(' ');
        if (ws != text.npos && !inline_code_ && !bold_ && spans_ < 128) {
            const auto rest = text.substr(ws);
            if (rest.size() >= 2 && (rest[0] == '-' || rest[0] == '*' || rest[0] == '+') && rest[1] == ' ') {
                if (ws > 0) console::print(stream, text.substr(0, ws));
                emit_span(rest.substr(0, 2), Style::BoldCyan);
                pos = ws + 2;
            }
        }
    }

    std::size_t seg = pos;
    for (std::size_t i = pos; i < text.size() && spans_ < 128;) {
        const char ch = text[i];
        if (ch == '`') {
            if (!inline_code_) {
                emit_span(text.substr(seg, i - seg), active_style());
                inline_code_ = true;
                seg = i;
                ++i;
            } else {
                ++i;
                emit_span(text.substr(seg, i - seg), Style::Cyan);
                inline_code_ = false;
                seg = i;
            }
            continue;
        }
        if (!inline_code_ && ch == '*') {
            if (i + 1 == text.size() && !end) {
                emit_span(text.substr(seg, i - seg), active_style());
                pending_ = "*";
                seg = text.size();
                break;
            }
            if (i + 1 < text.size() && text[i + 1] == '*') {
                if (!bold_) {
                    emit_span(text.substr(seg, i - seg), active_style());
                    bold_ = true;
                    seg = i;
                    i += 2;
                } else {
                    i += 2;
                    emit_span(text.substr(seg, i - seg), Style::Bold);
                    bold_ = false;
                    seg = i;
                }
                continue;
            }
        }
        ++i;
    }
    if (seg < text.size()) {
        emit_span(text.substr(seg), spans_ < 128 ? active_style() : Style::Plain);
    }
}

void MarkdownWriter::emit(FILE* stream, std::string_view text, bool end) {
    std::string joined;
    if (!pending_.empty()) {
        joined = std::exchange(pending_, {});
        joined.append(text);
        text = joined;
    }
    if (text.empty()) return;
    if (line_ == Line::Start) {
        if (!end && incomplete_prefix(text)) {
            pending_ = text;
            return;
        }
        const auto marker = fence_marker(text);
        if (marker && (!fence_ || marker == fence_)) {
            if (!fence_) {
                fence_ = marker;
                const auto lang = fence_language(text);
                if (is_hash_comment_language(lang)) {
                    fence_lang_known_ = true;
                    hash_comments_ = true;
                } else if (is_non_hash_comment_language(lang)) {
                    fence_lang_known_ = true;
                    hash_comments_ = false;
                } else {
                    fence_lang_known_ = false;
                    hash_comments_ = true;
                }
            } else {
                fence_ = 0;
                fence_lang_known_ = false;
                hash_comments_ = true;
            }
            line_ = Line::Dim;
        } else if (fence_) line_ = Line::Code;
        else if (heading(text)) line_ = Line::Heading;
        else if (text.starts_with("> ") || text == ">") line_ = Line::Dim;
        else if (end && horizontal_rule(text)) line_ = Line::Dim;
        else line_ = Line::Plain;
    }
    if (line_ == Line::Code) code(stream, text, end);
    else if (line_ == Line::Plain) plain(stream, text, end);
    else console::print_styled(stream, line_ == Line::Heading ? console::Style::BoldCyan : console::Style::Dim, text);
}

void MarkdownWriter::write(FILE* stream, std::string_view chunk) {
    if (!console::supports_color(stream)) {
        console::print(stream, pending_);
        pending_.clear();
        console::print(stream, chunk);
        return;
    }
    while (!chunk.empty()) {
        const auto nl = chunk.find('\n');
        auto line = chunk.substr(0, nl);
        if (nl != chunk.npos && line.ends_with('\r')) line.remove_suffix(1);
        emit(stream, line, nl != chunk.npos);
        if (nl == chunk.npos) return;
        console::print(stream, "\n");
        end_line();
        chunk.remove_prefix(nl + 1);
    }
}

void MarkdownWriter::end_line() {
    line_ = Line::Start;
    inline_code_ = false;
    bold_ = false;
    line_head_ = true;
    quote_ = 0;
    escaped_ = false;
    spans_ = 0;
    pending_.clear();
}

void MarkdownWriter::flush(FILE* stream) {
    if (!pending_.empty()) emit(stream, {}, true);
    end_line();
}

void MarkdownWriter::reset() {
    end_line();
    fence_ = 0;
    hash_comments_ = true;
    fence_lang_known_ = false;
}

} // namespace mint（命名空间结束）
