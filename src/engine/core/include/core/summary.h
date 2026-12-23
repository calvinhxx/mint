#pragma once

#include "core/message.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct SummaryEntry {
    std::uint64_t exchange;
    bool user;
    std::string text;
};

// Keep attributed excerpts from completed pairs. Never summarize a previous rendering.
// 保留已完成问答的原文摘录和来源，不对已渲染的摘要做二次摘要。
class ConversationSummary {
public:
    static constexpr std::size_t max_entries = 32;
    static constexpr std::size_t max_bytes = 4096;
    static constexpr std::size_t max_semantic_bytes = 2048;

    bool empty() const { return entries_.empty() && semantic_.empty(); }
    std::uint64_t exchanges() const { return exchanges_; }
    static ConversationSummary count_only(std::uint64_t exchanges) {
        ConversationSummary summary;
        summary.exchanges_ = exchanges;
        return summary;
    }
    const std::vector<SummaryEntry>& entries() const { return entries_; }
    void add(std::string_view question, std::string_view answer);
    void add_exchanges(std::span<const Message> exchanges);
    // Generated text has its own cutoff. Later local excerpts may correct it.
    // 生成的摘要单独记录覆盖到的轮次，之后的本地摘录可以修正它。
    const std::string& semantic() const { return semantic_; }
    std::uint64_t semantic_through() const { return semantic_through_; }
    void set_semantic(std::string text, std::uint64_t through);
    void clear_semantic() { semantic_.clear(); semantic_through_ = 0; }
    // A provider can measure each full line after wire escaping, including its newline.
    // 服务适配器可按传输转义后的完整行计量，包含换行符。
    using LineSize = std::size_t (*)(std::string_view);
    std::string render(std::size_t limit = max_bytes, LineSize measure = nullptr) const;
    static ConversationSummary restore(std::uint64_t exchanges, std::vector<SummaryEntry> entries,
                                       std::string semantic = {}, std::uint64_t through = 0);

private:
    std::uint64_t exchanges_ = 0;
    std::vector<SummaryEntry> entries_;
    std::string semantic_;
    std::uint64_t semantic_through_ = 0;
};

} // namespace mint（命名空间结束）
