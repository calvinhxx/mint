#pragma once

#include "cli/console.h"

#include <mutex>

namespace mint::console::detail {

std::string_view approval_heading(Approval kind);
std::string_view approval_prompt(Approval kind);
ApprovalDecision approval_decision(Approval kind, std::string_view reply);

// Serialize complete terminal frames across the spinner thread and main thread.
// 串行化后台指示器线程与主线程的完整终端画面。
std::mutex& stderr_mutex() noexcept;

// Only the renderer may emit control sequences. User and model text must pass through render first.
// 只有渲染层可以输出控制序列，用户和模型文本必须先经过 render 处理。
std::string render(FILE* stream, std::string_view text, Style style = Style::Plain, bool diff = false);
bool write_terminal_unlocked(FILE* stream, std::string_view bytes);
bool write_frame(std::string_view bytes);
bool write_bytes(FILE* stream, std::string_view bytes);
bool read_bytes(std::string& text, bool one_line);
void reset_pending_line() noexcept;
std::string pending_draft();
void preview_input(std::string text);
std::string_view tail(std::string_view text, std::size_t columns);

} // namespace mint::console::detail（命名空间结束）
