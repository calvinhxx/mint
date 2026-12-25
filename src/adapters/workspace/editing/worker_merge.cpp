#include "worker_merge.h"
#include "checkpoints/checkpoint_archive.h"
#include "checkpoints/checkpoint_hunks.h"
#include "core/cancellation.h"

#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

std::string_view first_line(std::string_view text) {
    const auto end = text.find('\n');
    return text.substr(0, end == text.npos ? end : end + 1);
}

std::string_view last_line(std::string_view text) {
    const auto start = text.size() < 2 ? text.npos : text.rfind('\n', text.size() - 2);
    return text.substr(start == text.npos ? 0 : start + 1);
}

// A repeated line can move an insertion or deletion by one line without changing the draft.
// 重复行可能导致插入或删除位置移动一行后仍得到相同的草稿。
bool ambiguous(std::string_view base, HunkSpan from, std::string_view replacement) {
    if (from.length && !replacement.empty()) return false;
    const auto changed = from.length ? from.text(base) : replacement;
    return last_line(base.substr(0, from.offset)) == last_line(changed) ||
           first_line(base.substr(from.offset + from.length)) == first_line(changed);
}

[[noreturn]] void conflict(std::size_t line) {
    throw std::runtime_error("Overlapping or ambiguous edits conflict near base line " + std::to_string(line + 1) + ".");
}

} // namespace（匿名命名空间）

std::string merge_worker_text(std::string_view base, const std::vector<std::string>& variants,
                              const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    constexpr auto limit = CheckpointArchive::max_file;
    if (base.size() > limit) throw std::runtime_error("Merge conflict: base file exceeds 4 MiB.");
    std::set<std::string_view> drafts;
    for (const auto& text : variants) {
        check_cancelled(cancelled);
        if (text.size() > limit) throw std::runtime_error("Merge conflict: draft exceeds 4 MiB.");
        if (text != base) drafts.emplace(text);
    }
    if (drafts.empty()) return std::string(base);
    if (drafts.size() == 1) return std::string(*drafts.begin());

    // Base coordinates never shift. Identical edits at the same interval collapse to one copy.
    // 基准文件的坐标始终不变。同一区间内的相同改动只保留一份。
    struct Change {
        std::size_t line;
        std::string_view text;
        bool expanded;
    };
    std::map<std::pair<std::size_t, std::size_t>, Change> edits;
    for (const auto draft : drafts) {
        check_cancelled(cancelled);
        const auto diff = checkpoint_hunks(base, draft);
        if (diff.truncated) throw std::runtime_error("Merge conflict: too many draft hunks.");
        for (const auto& [from, to] : diff.blocks) {
            const auto text = to.text(draft);
            if (ambiguous(base, from, text)) conflict(from.line);
            const Change change{from.line, text, to.count > from.count};
            const auto [it, added] = edits.emplace(std::pair{from.offset, from.length}, change);
            if (!added && it->second.text != text) conflict(from.line);
            if (edits.size() > CheckpointArchive::max_hunks)
                throw std::runtime_error("Merge conflict: too many combined hunks.");
        }
    }

    std::string result;
    const auto append = [&](std::string_view text) {
        if (text.size() > limit - result.size()) throw std::runtime_error("Merge conflict: result exceeds 4 MiB.");
        result += text;
    };
    std::size_t cursor = 0;
    bool last_insert = false, last_expansion = false;
    for (const auto& [range, change] : edits) {
        check_cancelled(cancelled);
        const auto [offset, length] = range;
        if (offset < cursor || (!result.empty() && !result.ends_with('\n'))) conflict(change.line);
        // A growing replacement may already contain a sibling's insertion at either edge.
        // 扩展行数的替换块可能已经包含其他子代理在其任一边界插入的内容。
        if (offset == cursor && ((last_insert && change.expanded) || (last_expansion && !length)))
            conflict(change.line);
        append(base.substr(cursor, offset - cursor));
        append(change.text);
        cursor = offset + length;
        last_insert = !length;
        last_expansion = change.expanded;
    }
    append(base.substr(cursor));
    return result;
}

} // namespace mint（命名空间结束）
