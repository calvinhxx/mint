#include "text_file.h"
#include "workspace/workspace.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace mint {
namespace fs = std::filesystem;
namespace workspace_detail {

constexpr std::size_t probe_bytes = 4096;

bool valid_file_text(std::string_view text, const std::function<bool()>& cancelled) {
    while (text.size() > chunk_bytes) {
        check_cancelled(cancelled);
        // Keep the entire UTF-8 code point in the next chunk.
        // 将跨越分块边界的 UTF-8 码点完整地留给下一块。
        auto end = chunk_bytes;
        while (end && (text[end] & 0xc0) == 0x80) --end;
        if (!end || !is_text(text.substr(0, end))) return false;
        text.remove_prefix(end);
    }
    check_cancelled(cancelled);
    return is_text(text);
}

// Searches skip non-text files, but charge every byte read, including probes.
// 搜索时跳过非文本文件，探测和后续读取的字节都计入预算。
std::string load_text(const fs::path& path, const std::function<bool()>& cancelled,
                      SearchBudget* budget) {
    check_cancelled(cancelled);
    const auto file_size = fs::file_size(path);
    if (!budget && file_size > max_file) throw std::runtime_error("File exceeds 4 MiB");
    // A binary prefix can rule out a match even when the full file exceeds a search limit.
    // 即使文件超出搜索上限，二进制前缀仍可排除该文件，无需报告文本截断。
    const auto first = file_size > probe_bytes ? probe_bytes : static_cast<std::size_t>(file_size);
    if (budget && first > budget->remaining) {
        budget->truncated = true;
        return {};
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot open file");
    const auto read = [&](char* dest, std::size_t bytes) {
        check_cancelled(cancelled);
        file.read(dest, static_cast<std::streamsize>(bytes));
        if (budget) budget->remaining -= static_cast<std::size_t>(file.gcount());
        if (!file) throw std::runtime_error("Failed to read file");
    };
    std::string text(first, '\0');
    read(text.data(), first);
    bool valid = is_text(text, first < file_size);
    if (valid && first < file_size) {
        if (budget && (file_size > max_file || file_size - first > budget->remaining)) {
            budget->truncated = true;
            return {};
        }
        const auto size = static_cast<std::size_t>(file_size);
        text.resize(size);
        for (auto pos = first; pos < size; pos += chunk_bytes)
            read(text.data() + pos, std::min(chunk_bytes, size - pos));
        valid = valid_file_text(text, cancelled);
    }
    if (!valid) {
        if (budget) return {};
        throw std::runtime_error("Expected UTF-8 text");
    }
    return text;
}

bool Lines::next(const std::function<bool()>& cancelled) {
    if (remaining.empty()) return false;
    if (number % 256 == 0) check_cancelled(cancelled);
    const auto pos = remaining.find('\n');
    text = remaining.substr(0, pos);
    remaining.remove_prefix(pos == remaining.npos ? remaining.size() : pos + 1);
    if (text.ends_with('\r')) text.remove_suffix(1);
    ++number;
    return true;
}

} // namespace workspace_detail（命名空间结束）

using namespace workspace_detail;

std::string Workspace::read_file(const std::string& relative, std::size_t offset,
                                 std::size_t limit, const std::function<bool()>& cancelled) const {
    if (!offset || !limit || limit > 200)
        throw std::runtime_error("Expected offset >= 1 and limit in 1..200");
    const auto path = resolve(relative, cancelled);
    if (!fs::is_regular_file(path)) throw std::runtime_error("Expected a regular file");
    const auto text = load_text(path, cancelled);
    // Remember the observed content hash so later edits can detect external modifications.
    // 记录本次读取的内容哈希，便于后续编辑检测磁盘上的外部修改。
    record_read(path.lexically_relative(root_path()), text);
    return numbered_lines(text, offset, limit, cancelled);
}

std::string workspace_detail::numbered_lines(std::string_view text, std::size_t offset, std::size_t limit,
                                             const std::function<bool()>& cancelled) {
    std::string result;
    Lines line{text};
    while (line.next(cancelled)) {
        if (line.number < offset) continue;
        const auto prefix = std::to_string(line.number) + ": ";
        if (line.text.size() > max_line) line.text = "[line omitted: exceeds 12 KiB]";
        if (line.number - offset == limit ||
            result.size() + prefix.size() + line.text.size() + 1 > max_payload) {
            result += "[next_offset=" + std::to_string(line.number) + "]\n";
            break;
        }
        result.append(prefix).append(line.text).push_back('\n');
    }
    if (result.empty() && offset > 1) throw std::runtime_error("Offset past end of file");
    return result;
}

} // namespace mint（命名空间结束）
