#pragma once

#include <cstdio>
#include <string>
#include <string_view>

namespace mint {

// Streaming line-level Markdown highlighter that preserves every character verbatim.
// 流式按行 Markdown 着色器，原样保留全部字符。
class MarkdownWriter {
public:
    void write(FILE* stream, std::string_view chunk);
    void flush(FILE* stream);
    void reset();

private:
    void emit(FILE* stream, std::string_view text, bool end);
    void plain(FILE* stream, std::string_view text, bool end);
    void code(FILE* stream, std::string_view text, bool end);
    void end_line();

    enum class Line { Start, Plain, Heading, Dim, Code };
    Line line_ = Line::Start;
    char fence_ = 0;
    bool hash_comments_ = true;
    bool fence_lang_known_ = false;
    bool inline_code_ = false;
    bool bold_ = false;
    bool line_head_ = true;
    char quote_ = 0;
    bool escaped_ = false;
    std::size_t spans_ = 0;
    std::string pending_;
};

} // namespace mint（命名空间结束）
