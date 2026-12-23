#include "spill_store.h"
#include "core/text.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {

void SpillStore::prune_before(std::chrono::steady_clock::time_point cutoff) const {
    // Entries are appended in monotonic steady_clock order, so expired items sit at the front.
    // 条目按单调 steady_clock 顺序追加，过期项始终位于队首。
    while (!entries_.empty() && entries_.front().created < cutoff) {
        total_bytes_ -= entries_.front().data.size();
        entries_.pop_front();
    }
}

void SpillStore::prune_expired() const {
    prune_before(std::chrono::steady_clock::now() - ttl);
}

std::string SpillStore::put(std::string content, bool capped) {
    const auto now = std::chrono::steady_clock::now();
    prune_before(now - ttl);
    if (content.size() > max_spill_bytes) {
        content.resize(max_spill_bytes);
        capped = true;
    }
    while (!entries_.empty() &&
           (entries_.size() >= max_spills || total_bytes_ + content.size() > max_total_bytes)) {
        total_bytes_ -= entries_.front().data.size();
        entries_.pop_front();
    }
    std::string id = "spill-" + std::to_string(++next_id_);
    total_bytes_ += content.size();
    entries_.push_back({id, std::move(content), capped, now});
    return id;
}

std::string SpillStore::read(std::string_view id, std::size_t offset, std::size_t limit) const {
    if (limit == 0 || limit > max_read_bytes)
        throw std::invalid_argument("Spill read limit must be between 1 and 8192 bytes.");
    prune_expired();
    const auto it = std::ranges::find(entries_, id, &Entry::id);
    if (it == entries_.end())
        throw std::runtime_error("Unknown or expired spill ID.");

    const auto total = it->data.size();
    if (offset >= total) {
        return "Spill " + it->id + " (" + std::to_string(total) +
               " bytes): offset at or past end of output.\n";
    }
    const auto count = std::min(limit, total - offset);
    const auto slice = clean_output(std::string_view(it->data).substr(offset, count));
    std::string report = "Spill " + it->id + " bytes " + std::to_string(offset) + ".." +
                         std::to_string(offset + count) + " of " + std::to_string(total);
    if (it->capped) report += " (archived limit 2 MiB reached)";
    report.push_back('\n');
    report += slice;
    if (!slice.empty() && !report.ends_with('\n')) report.push_back('\n');
    if (offset + count < total)
        report += "[next_offset: " + std::to_string(offset + count) + "]\n";
    else
        report += "[end of spill]\n";
    return report;
}

void SpillStore::clear() {
    entries_.clear();
    total_bytes_ = 0;
    // Keep next_id_ monotonic so cleared IDs are never aliased to newer outputs.
    // 保持 next_id_ 单调递增，避免已清空的 ID 被新输出复用。
}

} // namespace mint（命名空间结束）
