#include "core/text.h"

namespace mint {
namespace {

// A file probe can stop mid-character. Full strings must include every byte.
// 文件探测可能在字符中间结束。完整字符串必须包含每一个字节。
std::size_t character_size(std::string_view text, bool prefix) {
    const auto c = static_cast<unsigned char>(text.front());
    if (c < 0x80) return ((c >= 0x20 && c != 0x7f) || c == '\t' || c == '\n' || c == '\r') ? 1 : 0;
    if (c < 0xc2 || c > 0xf4) return 0;
    const std::size_t size = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (text.size() < size && !prefix) return 0;
    if (text.size() == 1) return 1;
    const auto second = static_cast<unsigned char>(text[1]);
    if ((c == 0xe0 && second < 0xa0) || (c == 0xed && second > 0x9f) ||
        (c == 0xf0 && second < 0x90) || (c == 0xf4 && second > 0x8f)) return 0;
    for (char byte : text.substr(1, size - 1))
        if ((byte & 0xc0) != 0x80) return 0;
    return text.size() < size ? text.size() : size;
}

} // namespace（匿名命名空间）

bool is_text(std::string_view text, bool prefix) {
    while (!text.empty()) {
        const auto size = character_size(text, prefix);
        if (!size) return false;
        text.remove_prefix(size);
    }
    return true;
}

// Reject terminal controls, line separators and direction overrides in previews.
// 在预览中拒绝终端控制符、行分隔符和文字方向覆盖符。
bool unsafe_display(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto first = static_cast<unsigned char>(text[i]);
        if (first == 0x7f || (first < 0x20 && first != '\t' && first != '\n' && first != '\r')) return true;
        if (i + 1 == text.size()) break;
        const auto second = static_cast<unsigned char>(text[i + 1]);
        if ((first == 0xc2 && second >= 0x80 && second <= 0x9f) ||
            (first == 0xd8 && second == 0x9c)) return true;
        if (first != 0xe2 || i + 2 >= text.size()) continue;
        const auto third = static_cast<unsigned char>(text[i + 2]);
        if (second == 0x80 && (third == 0x8e || third == 0x8f || (third >= 0xa8 && third <= 0xae)))
            return true;
        if (second == 0x81 && third >= 0xa6 && third <= 0xa9) return true;
    }
    return false;
}

// A program can emit binary data, and the capture limit can split UTF-8 characters.
// 程序可能输出二进制数据，截断位置也可能落在 UTF-8 字符内部。
std::string clean_output(std::string_view bytes, BareCarriageReturn cr) {
    std::string result;
    result.reserve(bytes.size());
    while (!bytes.empty()) {
        const auto size = character_size(bytes, false);
        const auto unit = bytes.substr(0, size);
        if (!size || unsafe_display(unit)) result += '?';
        else if (unit == "\r") {
            if (!bytes.starts_with("\r\n")) result += cr == BareCarriageReturn::Newline ? '\n' : '?';
        } else result += unit;
        bytes.remove_prefix(size ? size : 1);
    }
    return result;
}

std::string truncate_utf8(std::string_view text, std::size_t max_bytes, std::string_view suffix) {
    if (text.size() <= max_bytes) return std::string(text);
    // Step forward by UTF-8 lead bytes so truncation never splits a code point.
    // 按 UTF-8 首字节向前步进，避免截断位置落在多字节字符内部。
    std::size_t end = 0;
    while (end < max_bytes) {
        const auto lead = static_cast<unsigned char>(text[end]);
        std::size_t width = 1;
        if ((lead & 0xe0u) == 0xc0u) width = 2;
        else if ((lead & 0xf0u) == 0xe0u) width = 3;
        else if ((lead & 0xf8u) == 0xf0u) width = 4;
        if (end + width > max_bytes || end + width > text.size()) break;
        end += width;
    }
    std::string out(text.substr(0, end));
    out += suffix;
    return out;
}

std::string base64_encode(std::string_view bytes) {
    static constexpr char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    std::size_t i = 0;
    while (i + 3 <= bytes.size()) {
        const auto n = (static_cast<unsigned int>(static_cast<unsigned char>(bytes[i])) << 16) |
                       (static_cast<unsigned int>(static_cast<unsigned char>(bytes[i + 1])) << 8) |
                       static_cast<unsigned int>(static_cast<unsigned char>(bytes[i + 2]));
        out.push_back(table[(n >> 18) & 0x3fu]);
        out.push_back(table[(n >> 12) & 0x3fu]);
        out.push_back(table[(n >> 6) & 0x3fu]);
        out.push_back(table[n & 0x3fu]);
        i += 3;
    }
    const auto rem = bytes.size() - i;
    if (rem == 1) {
        const auto n = static_cast<unsigned int>(static_cast<unsigned char>(bytes[i])) << 16;
        out.push_back(table[(n >> 18) & 0x3fu]);
        out.push_back(table[(n >> 12) & 0x3fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        const auto n = (static_cast<unsigned int>(static_cast<unsigned char>(bytes[i])) << 16) |
                       (static_cast<unsigned int>(static_cast<unsigned char>(bytes[i + 1])) << 8);
        out.push_back(table[(n >> 18) & 0x3fu]);
        out.push_back(table[(n >> 12) & 0x3fu]);
        out.push_back(table[(n >> 6) & 0x3fu]);
        out.push_back('=');
    }
    return out;
}

bool valid_identifier(std::string_view name, std::size_t max_bytes) noexcept {
    if (name.empty() || name.size() > max_bytes) return false;
    for (const char ch : name) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

bool valid_header_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128) return false;
    for (const char ch : name) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
        if (!ok) return false;
    }
    return true;
}

bool is_reserved_http_header(std::string_view lower_name) noexcept {
    return lower_name == "host" || lower_name == "content-length" || lower_name == "content-type" ||
           lower_name == "accept" || lower_name == "mcp-session-id" ||
           lower_name == "transfer-encoding" || lower_name == "connection";
}

std::size_t json_escaped_size(std::string_view text) noexcept {
    std::size_t size = text.size();
    for (const char c : text) {
        if (c == '"' || c == '\\' || c == '\n' || c == '\t' || c == '\r' || c == '\b' || c == '\f') {
            ++size;
        } else if (static_cast<unsigned char>(c) < 32) {
            size += 5;
        }
    }
    return size;
}

std::string strip_jsonc(std::string_view input) {
    // Blank comments instead of erasing them so tokens cannot join and error offsets remain stable.
    // 用空格覆盖注释，避免相邻词法单元粘连，同时保留原始报错位置。
    std::string out(input);
    std::size_t trailing = input.npos;
    char previous = 0;
    for (std::size_t i = 0; i < input.size();) {
        const char ch = input[i];
        if (ch == '/' && i + 1 < input.size() && (input[i + 1] == '/' || input[i + 1] == '*')) {
            std::size_t end;
            if (input[i + 1] == '/') {
                end = input.find_first_of("\r\n", i + 2);
                if (end == input.npos) end = input.size();
            } else {
                end = input.find("*/", i + 2);
                if (end == input.npos) break;
                end += 2;
            }
            for (; i < end; ++i)
                if (out[i] != '\n' && out[i] != '\r') out[i] = ' ';
            continue;
        }
        ++i;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        if (ch == '"') {
            while (i < input.size()) {
                const char byte = input[i++];
                if (byte == '"') break;
                if (byte == '\\' && i < input.size()) ++i;
            }
        }
        if ((ch == ']' || ch == '}') && trailing != input.npos) out[trailing] = ' ';
        trailing = ch == ',' && previous && previous != '[' && previous != '{' && previous != ','
            ? i - 1 : input.npos;
        previous = ch;
    }
    return out;
}

} // namespace mint（命名空间结束）
