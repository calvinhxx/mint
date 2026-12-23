#include "checkpoint_diff.h"
#include "core/text.h"
#include "checkpoints/checkpoint_hunks.h"

#include <algorithm>

namespace mint {
namespace {

constexpr std::string_view truncated = "[diff truncated]\n";
constexpr std::string_view unsafe = "[diff hidden: unsupported control characters]\n";
constexpr std::string_view no_newline = "\\ No newline at end of file\n";
constexpr std::size_t max_preview = 48 * 1024 - unsafe.size();

// Preserve line terminators for comparison, including a missing final newline.
// 比较时保留换行符，区分文件末尾是否换行。
std::string_view first_line(std::string_view text) {
    const auto end = text.find('\n');
    return text.substr(0, end == text.npos ? end : end + 1);
}

std::string range(std::size_t offset, std::size_t count) {
    return std::to_string(count ? offset + 1 : offset) + "," + std::to_string(count);
}

bool append(std::string& out, char sign, std::size_t count, std::string_view& remaining) {
    for (std::size_t i = 0; i < count; ++i) {
        auto line = first_line(remaining);
        remaining.remove_prefix(line.size());
        const bool terminated = line.ends_with('\n');
        if (line.ends_with("\r\n")) line.remove_suffix(2);
        else if (terminated) line.remove_suffix(1);
        if (out.size() + line.size() + 2 + (terminated ? 0 : no_newline.size()) > max_preview)
            return false;
        if (!is_text(line) || unsafe_display(line) || line.find('\r') != line.npos) {
            out += unsafe;
            return false;
        }
        out += sign;
        out += line;
        out += '\n';
        if (!terminated) out += no_newline;
    }
    return true;
}

} // namespace（匿名命名空间）

std::string checkpoint_diff(std::string_view path, bool created,
                            std::string_view before, std::string_view after,
                            std::span<const std::size_t> omitted, bool numbered, bool extended,
                            const CheckpointHunks* prepared) {
    if (created) before = {};
    else if (before == after) return {};
    if (path.empty() || path.size() > 1024 || path.find_first_of("\r\n\t") != path.npos ||
        !is_text(path) || unsafe_display(path)) return "[invalid diff path]\n";
    std::string out = created ? "--- /dev/null" : "--- a/" + std::string(path);
    out += "\n+++ b/";
    out += path;
    out += '\n';
    if (created && after.empty()) return out + "[empty file]\n";
    const bool crlf = before.find("\r\n") != before.npos || after.find("\r\n") != after.npos;
    const auto computed = prepared ? CheckpointHunks{} : checkpoint_hunks(before, after, extended);
    const auto& changes = prepared ? *prepared : computed;
    for (std::size_t i = 0; i < changes.blocks.size(); ++i) {
        if (std::ranges::binary_search(omitted, i + 1)) continue;
        const auto& [old_span, new_span] = changes.blocks[i];
        auto header = "@@ -" + range(old_span.line, old_span.count) +
                      " +" + range(new_span.line, new_span.count) + (crlf ? " @@ CRLF" : " @@");
        const auto old_bytes = old_span.text(before), new_bytes = new_span.text(after);
        if (!old_bytes.empty() && !new_bytes.empty()) {
            if (old_bytes.ends_with("\r\n") && new_bytes.ends_with('\n') && !new_bytes.ends_with("\r\n"))
                header += " [CRLF -> LF]";
            if (new_bytes.ends_with("\r\n") && old_bytes.ends_with('\n') && !old_bytes.ends_with("\r\n"))
                header += " [LF -> CRLF]";
        }
        if (numbered && !created) header += " Hunk #" + std::to_string(i + 1);
        header += '\n';
        if (out.size() + header.size() > max_preview) return out + std::string(truncated);
        out += header;
        auto removed = old_span.text(before), added = new_span.text(after);
        if (!append(out, '-', old_span.count, removed) || !append(out, '+', new_span.count, added))
            return out.ends_with(unsafe) ? out : out + std::string(truncated);
    }
    if (changes.truncated) out += truncated;
    return out;
}

} // namespace mint（命名空间结束）
