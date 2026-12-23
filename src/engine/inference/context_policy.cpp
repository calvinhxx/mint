#include "inference/context_policy.h"

#include <algorithm>
#include <limits>

namespace mint {

ContextPolicy context_policy(ModelWindow window, std::uint64_t output_limit) {
    const bool fallback = !window.context && !window.input;
    if (window.output) output_limit = std::min(output_limit, window.output);
    if (fallback) window.context = 32768;
    // A small context must retain space for the prompt even with a high configured output cap.
    // 即使输出上限很高，小窗口也应给输入保留空间。
    if (window.context)
        output_limit = std::min(output_limit, std::max<std::uint64_t>(16, window.context / 4));
    else
        window.context = window.input + std::min(output_limit, std::numeric_limits<std::uint64_t>::max() - window.input);
    const auto reserve = std::min(window.context, output_limit);
    auto capacity = window.context - reserve;
    if (window.input) capacity = std::min(capacity, window.input);
    return {window.context, capacity, capacity - capacity / 5, capacity / 2, reserve, fallback};
}

std::uint64_t estimate_tokens(std::size_t bytes) {
    return bytes / 3 + (bytes % 3 != 0);
}

std::uint64_t history_tokens(std::span<const Message> messages) {
    std::uint64_t total = 0;
    for (const auto& message : messages) total += 4 + estimate_tokens(message.content.size());
    return total;
}

std::size_t archive_count(std::span<const Message> history, ContextPolicy policy,
                          std::uint64_t occupancy, bool previously_compacted) {
    if (occupancy < policy.trigger || history.size() < 4) return 0;
    const auto wanted = occupancy - policy.target;
    std::size_t count = 0;
    std::uint64_t released = 0;
    // Keep the newest complete exchange. Drain a batch to leave headroom for later turns.
    // 保留最新完整问答，一次归档一批，为后续对话留出空间。
    while (history.size() >= 4 && released < wanted) {
        released += history_tokens(history.first(2));
        history = history.subspan(2);
        ++count;
    }
    // A large static prompt can keep usage high even after a successful compaction.
    // 固定提示很大时，压缩后占用率仍可能较高，避免反复归档极少量内容。
    if (previously_compacted && count < 3 && released < policy.capacity / 8) return 0;
    return count;
}

} // namespace mint（命名空间结束）
