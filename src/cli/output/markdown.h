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
    void emit_line(FILE* stream, std::string_view line, bool newline);

    bool in_code_fence_ = false;
    bool line_decided_plain_ = false;
    std::string line_buf_;
};

} // namespace mint（命名空间结束）
