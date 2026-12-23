#pragma once

#include <string>
#include <string_view>

namespace mint {

bool is_text(std::string_view text, bool prefix = false);
bool unsafe_display(std::string_view text);
enum class BareCarriageReturn { Newline, Placeholder };
std::string clean_output(std::string_view bytes, BareCarriageReturn cr = BareCarriageReturn::Newline);
std::string truncate_utf8(std::string_view text, std::size_t max_bytes, std::string_view suffix = {});
std::string base64_encode(std::string_view bytes);

} // namespace mint（命名空间结束）
