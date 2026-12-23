#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

// Each block uses immutable byte and line offsets. Its one-based index survives partial undo.
// 每个变更块使用不可变的字节和行偏移量。部分撤销后保留从 1 开始的原始编号。
struct HunkSpan {
    std::size_t offset, length, line, count;
    std::string_view text(std::string_view file) const { return file.substr(offset, length); }
};

struct CheckpointHunk {
    HunkSpan before, after;
};

struct CheckpointHunks {
    std::vector<CheckpointHunk> blocks;
    bool truncated = false;
};

CheckpointHunks checkpoint_hunks(std::string_view before, std::string_view after, bool extended = true);
std::string projected_text(std::string_view before, std::string_view after,
                           const std::vector<std::size_t>& undone, bool extended = true);
std::string projected_text(std::string_view before, std::string_view after,
                           const std::vector<std::size_t>& undone, const CheckpointHunks& changes);
std::uint64_t hunk_checksum(std::string_view result);

} // namespace mint（命名空间结束）
