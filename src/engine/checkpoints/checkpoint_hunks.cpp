#include "checkpoints/checkpoint_hunks.h"
#include "core/hash.h"
#include "checkpoints/checkpoint_archive.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

constexpr std::size_t lookahead = 256;

// Preserve line terminators for comparison, including a missing final newline.
// 比较时保留换行符，区分文件末尾是否换行。
std::string_view first_line(std::string_view text) {
    const auto end = text.find('\n');
    return text.substr(0, end == text.npos ? end : end + 1);
}

std::string_view last_line(std::string_view text) {
    if (text.size() < 2) return text;
    const auto start = text.rfind('\n', text.size() - 2);
    return text.substr(start == text.npos ? 0 : start + 1);
}

std::size_t line_count(std::string_view text) {
    return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) +
           (!text.empty() && !text.ends_with('\n'));
}

// Find a nearby common line without building a line index for the entire file.
// 在有限范围内寻找相同行，避免为整个文件构建行索引。
std::pair<std::size_t, std::size_t> hunk(std::string_view before, std::string_view after, bool extended) {
    if (before.empty() || after.empty()) return {line_count(before), line_count(after)};
    std::vector<std::string_view> removed, added;
    for (std::size_t i = 0; i <= lookahead; ++i) {
        const auto old_line = first_line(before);
        const auto new_line = first_line(after);
        if (old_line == new_line) break;
        const auto old_match = std::find(removed.begin(), removed.end(), new_line);
        if (old_match != removed.end())
            return {static_cast<std::size_t>(old_match - removed.begin()), added.size()};
        const auto new_match = std::find(added.begin(), added.end(), old_line);
        if (new_match != added.end())
            return {removed.size(), static_cast<std::size_t>(new_match - added.begin())};
        if (!old_line.empty()) removed.push_back(old_line);
        if (!new_line.empty()) added.push_back(new_line);
        before.remove_prefix(old_line.size());
        after.remove_prefix(new_line.size());
    }
    if (removed.size() > lookahead || added.size() > lookahead) {
        if (!extended) return {removed.size() + line_count(before), added.size() + line_count(after)};
        // Beyond the local window, scan for a long insertion, deletion or equal-length replacement.
        // 超出局部窗口后，继续线性查找长插入、长删除或等长替换的结束位置。
        auto old_count = removed.size(), new_count = added.size();
        while (!before.empty() || !after.empty()) {
            const auto left = first_line(before), right = first_line(after);
            if (right == removed.front()) return {0, new_count};
            if (left == added.front()) return {old_count, 0};
            if (left == right) break;
            old_count += !left.empty();
            new_count += !right.empty();
            before.remove_prefix(left.size());
            after.remove_prefix(right.size());
        }
        return {old_count, new_count};
    }
    return {removed.size(), added.size()};
}

HunkSpan take(std::string_view& text, std::size_t end, std::size_t& line, std::size_t count) {
    const auto offset = end - text.size();
    for (std::size_t i = 0; i < count; ++i) text.remove_prefix(first_line(text).size());
    line += count;
    return {offset, end - text.size() - offset, line - count, count};
}

} // namespace（匿名命名空间）

CheckpointHunks checkpoint_hunks(std::string_view before, std::string_view after, bool extended) {
    CheckpointHunks result;
    // Keep unchanged tails private even when an insertion exceeds the lookahead.
    // 即使插入行数超过前瞻范围，也不展示末尾未改动的内容。
    while (!before.empty() && !after.empty()) {
        const auto tail = last_line(before);
        if (tail != last_line(after)) break;
        before.remove_suffix(tail.size());
        after.remove_suffix(tail.size());
    }
    const auto old_end = before.size(), new_end = after.size();
    std::size_t old_offset = 0, new_offset = 0;
    while (!before.empty() || !after.empty()) {
        const auto line = first_line(before);
        if (line == first_line(after)) {
            before.remove_prefix(line.size());
            after.remove_prefix(line.size());
            ++old_offset;
            ++new_offset;
            continue;
        }
        if (result.blocks.size() == CheckpointArchive::max_hunks) {
            result.truncated = true;
            break;
        }
        const auto [removed, added] = hunk(before, after, extended);
        result.blocks.push_back({take(before, old_end, old_offset, removed),
                                 take(after, new_end, new_offset, added)});
    }
    return result;
}

std::string projected_text(std::string_view before, std::string_view after,
                           const std::vector<std::size_t>& undone, bool extended) {
    if (undone.empty()) return std::string(after);
    return projected_text(before, after, undone, checkpoint_hunks(before, after, extended));
}

std::string projected_text(std::string_view before, std::string_view after,
                           const std::vector<std::size_t>& undone, const CheckpointHunks& changes) {
    if (changes.truncated) throw std::runtime_error("Too many checkpoint hunks.");
    std::string result;
    std::size_t pos = 0, last = 0;
    for (const auto id : undone) {
        if (id <= last || id > changes.blocks.size()) throw std::runtime_error("Invalid checkpoint hunk.");
        const auto& block = changes.blocks[id - 1];
        result += after.substr(pos, block.after.offset - pos);
        result += block.before.text(before);
        pos = block.after.offset + block.after.length;
        last = id;
    }
    result += after.substr(pos);
    return result;
}

// Verify the staged output after interruption without copying later user edits into the journal.
// 中断恢复时校验暂存结果，不把用户后续修改写入日志。
std::uint64_t hunk_checksum(std::string_view result) {
    return fnv1a_64(result);
}

} // namespace mint（命名空间结束）
