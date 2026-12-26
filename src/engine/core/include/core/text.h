#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace mint {

bool is_text(std::string_view text, bool prefix = false);
bool unsafe_display(std::string_view text);
enum class BareCarriageReturn { Newline, Placeholder };
std::string clean_output(std::string_view bytes, BareCarriageReturn cr = BareCarriageReturn::Newline);
std::string truncate_utf8(std::string_view text, std::size_t max_bytes, std::string_view suffix = {});
std::string base64_encode(std::string_view bytes);

// Shared identifier, HTTP header, and JSON-escape sizing helpers across modules.
// 跨模块共用的标识符、HTTP 请求头和 JSON 转义长度校验辅助函数。
bool valid_identifier(std::string_view name, std::size_t max_bytes = 48) noexcept;
bool valid_header_name(std::string_view name) noexcept;
bool is_reserved_http_header(std::string_view lower_name) noexcept;
std::size_t json_escaped_size(std::string_view text) noexcept;
// Strip // line comments, /* */ block comments, and safe trailing commas outside JSON strings.
// 移除 JSON 字符串外部的 // 单行注释、/* */ 块注释以及安全尾逗号。
std::string strip_jsonc(std::string_view input);

} // namespace mint（命名空间结束）
