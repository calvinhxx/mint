#include "hunk_merge.h"
#include "core/cancellation.h"
#include "checkpoints/checkpoint_archive.h"
#include "checkpoints/checkpoint_hunks.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace mint {
namespace {

std::string_view first_line(std::string_view text) {
    const auto end = text.find('\n');
    return text.substr(0, end == text.npos ? end : end + 1);
}

std::string_view previous_line(std::string_view text, std::size_t pos) {
    const auto prev = pos < 2 ? text.npos : text.rfind('\n', pos - 2);
    const auto start = prev == text.npos ? 0 : prev + 1;
    return text.substr(start, pos - start);
}

// Index just the requested fragments and their anchors. Each input is scanned once, regardless of file size.
// 仅索引待撤销片段及其锚点。无论文件大小，每份输入只扫描一次。
class MatchIndex {
public:
    void add(std::string_view text, std::size_t start, std::size_t length) {
        const auto left = previous_line(text, start);
        const auto right = first_line(text.substr(start + length));
        if (length) {
            watch(text.substr(start, length));
            watch(left);
            watch(right);
        } else watch(text.substr(start - left.size(), left.size() + right.size()));
    }

    void scan(std::string_view text, bool live, const std::function<bool()>& cancelled) {
        std::size_t lines = 0;
        while (!text.empty()) {
            if (!(lines++ % 4096)) check_cancelled(cancelled);
            const auto line = first_line(text);
            if (const auto bucket = buckets_.find(line); bucket != buckets_.end()) {
                for (auto& match : bucket->second) {
                    auto& count = live ? match.live : match.expected;
                    if (count == 2) continue;
                    // Bound work on multiline patterns with identical first lines, not on file length per hunk.
                    // 限制相同首行的多行片段比较开销，不为每个变更块重复扣除文件长度。
                    if (match.text.size() > budget_)
                        throw std::runtime_error("Hunk comparison limit reached. Select fewer hunks.");
                    budget_ -= match.text.size();
                    if (text.starts_with(match.text) &&
                        (match.text.ends_with('\n') || text.size() == match.text.size())) ++count;
                }
            }
            text.remove_prefix(line.size());
        }
    }

    bool unique_at(std::string_view live, std::size_t pos, std::string_view needle) const {
        if (needle.empty() || pos > live.size() || (pos && live[pos - 1] != '\n') ||
            !live.substr(pos).starts_with(needle) || (!needle.ends_with('\n') && pos + needle.size() != live.size()))
            return false;
        const auto& bucket = buckets_.at(first_line(needle));
        const auto match = std::ranges::find(bucket, needle, &Match::text);
        return match != bucket.end() && match->live == 1 && match->expected == 1;
    }

private:
    struct Match {
        std::string_view text;
        unsigned expected = 0, live = 0;
    };

    void watch(std::string_view text) {
        if (text.empty()) return;
        auto& bucket = buckets_[first_line(text)];
        if (std::ranges::find(bucket, text, &Match::text) == bucket.end()) bucket.push_back({text});
    }

    std::unordered_map<std::string_view, std::vector<Match>> buckets_;
    std::size_t budget_ = 128 * 1024 * 1024;
};

// Map the original range through disjoint user edits only. Never search elsewhere for a replacement.
// 仅跨越不相交的用户修改来映射原区间，不能改到其他恰好含有相同文字的位置。
std::optional<std::size_t> locate(std::string_view expected, std::string_view live, const CheckpointHunks& edits,
                                  std::size_t start, std::size_t length, const MatchIndex& index) {
    std::size_t mapped = start;
    for (const auto& [from, to] : edits.blocks) {
        if (from.offset + from.length <= start) {
            mapped = to.offset + to.length + (start - from.offset - from.length);
        } else if (from.offset >= start + length) break;
        else return {};
    }
    const auto left = previous_line(expected, start);
    const auto right = first_line(expected.substr(start + length));
    if (!length) {
        // A deletion needs both unchanged neighbors or the same file boundary.
        // 恢复删除块时，两侧相邻行或文件边界必须仍然相接。
        if ((start == 0) != (mapped == 0) || (start == expected.size()) != (mapped == live.size()) ||
            mapped < left.size() || !index.unique_at(live, mapped - left.size(),
                expected.substr(start - left.size(), left.size() + right.size()))) return {};
    } else {
        if (!index.unique_at(live, mapped, expected.substr(start, length))) return {};
        const bool boundary = (!start && !mapped) ||
                              (start + length == expected.size() && mapped + length == live.size());
        if (!boundary && !(mapped >= left.size() && index.unique_at(live, mapped - left.size(), left)) &&
            !index.unique_at(live, mapped + length, right)) return {};
    }
    return mapped;
}

} // namespace（匿名命名空间）

HunkPlan plan_hunk_undo(std::string_view before, std::string_view after,
                        const std::vector<std::size_t>& undone, std::string_view live,
                        const std::vector<std::size_t>& requested, const std::function<bool()>& cancelled,
                        bool extended) {
    check_cancelled(cancelled);
    HunkPlan plan;
    plan.changes = checkpoint_hunks(before, after, extended);
    const auto& changes = plan.changes;
    if (changes.truncated) throw std::runtime_error("Too many changes for hunk undo.");
    const auto count = changes.blocks.size();
    std::vector<bool> wanted(count, requested.empty());
    for (const auto id : requested) {
        if (!id || id > count || wanted[id - 1] || std::ranges::binary_search(undone, id))
            throw std::runtime_error("Unknown, repeated or already undone hunk. Review /diff.");
        wanted[id - 1] = true;
    }
    const auto restored_text = undone.empty() ? std::string{} : projected_text(before, after, undone, changes);
    const auto expected = undone.empty() ? after : std::string_view(restored_text);
    plan.external = expected != live;
    const auto edits = plan.external ? checkpoint_hunks(expected, live) : CheckpointHunks{};
    if (edits.truncated) throw std::runtime_error("Too many later edits to locate hunks safely.");

    std::vector<std::size_t> offsets(count);
    MatchIndex index;
    std::size_t removed = 0, restored = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& [old_span, span] = changes.blocks[i];
        offsets[i] = span.offset - removed + restored;
        if (std::ranges::binary_search(undone, i + 1)) {
            removed += span.length;
            restored += old_span.length;
            wanted[i] = false;
        } else if (plan.external && wanted[i]) {
            index.add(expected, offsets[i], span.length);
        }
    }
    if (plan.external) {
        index.scan(expected, false, cancelled);
        index.scan(live, true, cancelled);
    }

    std::size_t cursor = 0, projected_size = expected.size();
    for (std::size_t i = 0; i < count; ++i) {
        check_cancelled(cancelled);
        const auto& [old_span, span] = changes.blocks[i];
        if (wanted[i]) {
            const auto start = offsets[i];
            const auto pos = plan.external ? locate(expected, live, edits, start, span.length, index)
                                           : std::optional<std::size_t>{start};
            const auto replacement = old_span.text(before);
            if (pos && *pos >= cursor && *pos <= live.size() && live.substr(*pos).starts_with(span.text(after)) &&
                (replacement.empty() || replacement.ends_with('\n') || *pos + span.length == live.size())) {
                plan.result += live.substr(cursor, *pos - cursor);
                plan.result += replacement;
                cursor = *pos + span.length;
                projected_size = projected_size - span.length + replacement.size();
                plan.selected.push_back(i + 1);
                continue;
            }
            plan.skipped.push_back(i + 1);
        }
        plan.omitted.push_back(i + 1);
    }
    plan.result += live.substr(cursor);
    plan.complete = plan.selected.size() + undone.size() == count;
    if (plan.result.size() > CheckpointArchive::max_file || projected_size > CheckpointArchive::max_file)
        throw std::runtime_error("Hunk undo would exceed the file size limit.");
    return plan;
}

} // namespace mint（命名空间结束）
