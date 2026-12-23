#pragma once

#include "cli/console.h"

#include <mutex>

namespace mint::console::detail {

inline const char* web_prompt(Approval kind) {
    return kind == Approval::Search ? "Search the web? [y/a/N] " : "Fetch these links? [y/a/N] ";
}
ApprovalDecision web_decision(std::string_view reply);

// Serialize stderr writes across the spinner thread and main thread.
// 串行化后台指示器线程与主线程对 stderr 的写入。
std::mutex& stderr_mutex() noexcept;

// Redirected streams and POSIX terminals use the same UTF-8 byte path.
// 重定向流和 POSIX 终端共用 UTF-8 字节读写逻辑。
std::string format_output(std::string_view text, bool crlf);
const char* sgr_code(Style style) noexcept;
void print_bytes_unlocked(FILE* stream, std::string_view text);
void print_bytes(FILE* stream, std::string_view text);
bool read_bytes(std::string& text, bool one_line);

} // namespace mint::console::detail（命名空间结束）
