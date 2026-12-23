#include "document.h"
#include "core/text.h"

#include <nlohmann/json.hpp>

#include <algorithm>

namespace mint::lsp_detail {
namespace {

using Json = nlohmann::json;
constexpr std::size_t max_diagnostics = 64;

const char* severity_name(int severity) noexcept {
    switch (severity) {
    case 1: return "error";
    case 2: return "warning";
    case 3: return "info";
    case 4: return "hint";
    default: return "diag";
    }
}

std::string_view line_slice(std::string_view text, std::int64_t line_1based) noexcept {
    if (line_1based < 1 || text.empty()) return {};
    std::int64_t current = 1;
    std::size_t pos = 0;
    while (current < line_1based) {
        const auto nl = text.find('\n', pos);
        if (nl == text.npos) return {};
        pos = nl + 1;
        ++current;
    }
    const auto end = text.find('\n', pos);
    auto line = text.substr(pos, end == text.npos ? text.size() - pos : end - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return line;
}

std::size_t utf8_sequence_len(unsigned char byte) noexcept {
    if ((byte & 0x80u) == 0u) return 1;
    if ((byte & 0xe0u) == 0xc0u) return 2;
    if ((byte & 0xf0u) == 0xe0u) return 3;
    if ((byte & 0xf8u) == 0xf0u) return 4;
    return 1;
}

// Convert a 1-based Unicode scalar column to a 0-based LSP UTF-16 code unit offset.
// 将从 1 开始的 Unicode 标量列号转换为从 0 开始的 LSP UTF-16 代码单元偏移。
std::int64_t column_to_utf16(std::string_view line_text, std::int64_t col_1based) noexcept {
    if (col_1based <= 1) return 0;
    std::int64_t remaining = col_1based - 1;
    std::int64_t units = 0;
    std::size_t i = 0;
    while (remaining > 0 && i < line_text.size()) {
        const auto byte = static_cast<unsigned char>(line_text[i]);
        const auto len = utf8_sequence_len(byte);
        units += (len == 4) ? 2 : 1;
        i += std::min(len, line_text.size() - i);
        --remaining;
    }
    return units + remaining;
}

// Convert a 0-based LSP UTF-16 code unit offset back to a 1-based Unicode scalar column.
// 将从 0 开始的 LSP UTF-16 代码单元偏移转换回从 1 开始的 Unicode 标量列号。
std::size_t utf16_to_column(std::string_view line_text, std::size_t utf16_char) noexcept {
    std::size_t units = 0;
    std::size_t col = 1;
    std::size_t i = 0;
    while (units < utf16_char && i < line_text.size()) {
        const auto byte = static_cast<unsigned char>(line_text[i]);
        const auto len = utf8_sequence_len(byte);
        const std::size_t step = (len == 4) ? 2 : 1;
        if (units + step > utf16_char) break;
        units += step;
        i += std::min(len, line_text.size() - i);
        ++col;
    }
    return col + (utf16_char - units);
}

} // namespace（匿名命名空间）

std::int64_t lsp_offset(std::string_view text, std::int64_t line, std::int64_t column) noexcept {
    return column_to_utf16(line_slice(text, line), column);
}

std::optional<std::pair<std::size_t, std::size_t>> extract_start(const Json& range,
                                                                 std::string_view doc_text) {
    if (!range.is_object() || !range.contains("start") || !range["start"].is_object()) return std::nullopt;
    const auto& start = range["start"];
    if (!start.contains("line") || !start["line"].is_number_integer() ||
        !start.contains("character") || !start["character"].is_number_integer()) return std::nullopt;
    const auto line_1based = static_cast<std::size_t>(std::max<std::int64_t>(0, start["line"].get<std::int64_t>()) + 1);
    const auto raw_char = static_cast<std::size_t>(std::max<std::int64_t>(0, start["character"].get<std::int64_t>()));
    const auto col_1based = doc_text.empty()
                                ? (raw_char + 1)
                                : utf16_to_column(line_slice(doc_text, static_cast<std::int64_t>(line_1based)), raw_char);
    return std::pair{line_1based, col_1based};
}

void OpenDocument::publish(const Json& params) {
    // Older servers omit the version. Never accept a mismatched explicit version.
    // 旧服务端可能省略版本号，若明确给出不匹配的版本号则忽略报告。
    if (const auto v = params.find("version"); v != params.end() && !v->is_null() &&
        (!v->is_number_integer() || *v != version)) return;
    if (const auto list = params.find("diagnostics"); list != params.end()) record(*list);
}

void OpenDocument::record(const Json& diagnostics) {
    if (!diagnostics.is_array()) return;
    std::string out;
    std::size_t count = 0;
    for (const auto& entry : diagnostics) {
        if (!entry.is_object()) continue;
        if (count++ == max_diagnostics) {
            out += "[diagnostics truncated]\n";
            break;
        }
        if (const auto it = entry.find("range"); it != entry.end()) {
            if (const auto pos = extract_start(*it, text))
                out += std::to_string(pos->first) + ":" + std::to_string(pos->second) + " ";
        }
        const int severity = entry.contains("severity") && entry["severity"].is_number_integer()
                                 ? entry["severity"].get<int>() : 0;
        const auto message = entry.contains("message") && entry["message"].is_string()
                                 ? clean_output(entry["message"].get_ref<const std::string&>())
                                 : std::string("diagnostic");
        out += "[" + std::string(severity_name(severity)) + "] " + message + '\n';
    }
    if (!out.empty() || diagnostics.empty()) report = std::move(out);
}

std::string OpenDocument::render(std::size_t limit, bool post_edit) const {
    if (!report) return post_edit ? "[LSP diagnostics pending]\n" : "Diagnostics pending for this version.\n";
    if (report->empty()) return post_edit ? "" : "No diagnostics reported.\n";
    return truncate_utf8((post_edit ? "[LSP diagnostics]\n" : "") + *report, limit, "\n[diagnostics truncated]");
}

} // namespace mint::lsp_detail（命名空间结束）
