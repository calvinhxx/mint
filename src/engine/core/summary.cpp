#include "core/summary.h"
#include "core/text.h"

#include <algorithm>
#include <functional>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

constexpr std::size_t excerpt_limit = 320;
constexpr std::size_t per_message = 3;

struct Signal {
    int priority = 0;
    std::size_t position = 0;
};

// Rank explicit requirements, decisions and unfinished work above general discussion.
// 明确的约束、决定和未完成工作优先于普通讨论。
Signal signal(std::string_view text) {
    std::string lower(text);
    for (auto& c : lower)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    const auto first = [&](std::initializer_list<std::string_view> terms) {
        auto at = lower.npos;
        for (auto term : terms) at = std::min(at, lower.find(term));
        return at;
    };
    auto at = first({"correction", "supersede", "instead of", "no longer", "更正", "改为", "改用", "不再", "撤销"});
    if (at != lower.npos) return {10, at};
    at = first({"must", "never ", "do not ", "don't ", "requirement", "constraint",
                "必须", "禁止", "只允许", "不能", "不得", "不要", "约束", "要求", "保留"});
    if (at != lower.npos) return {8, at};
    at = first({"decision", "decided", "agreed", "goal", "remember", "prefer", "blocked", "todo",
                "next step", "remaining", "决定", "确定", "采用", "目标", "记住", "偏好", "待办",
                "待处理", "下一步", "阻塞", "尚未", "未完成"});
    if (at != lower.npos) return {6, at};
    at = first({"passed", "failed", "error", "verified", "fixed", "completed", "通过", "失败", "验证",
                "完成", "修复", "错误", "接口", "版本", "/", "`", "--"});
    if (at != lower.npos) return {3, at};
    return {};
}

std::string excerpt(std::string_view text, std::size_t focus) {
    if (text.size() <= excerpt_limit) return std::string(text);
    constexpr auto width = excerpt_limit - 6;
    auto start = focus > 72 ? std::min(focus - 72, text.size() - width) : 0;
    auto end = start + width;
    while (start && (text[start] & 0xc0) == 0x80) ++start;
    while (end < text.size() && (text[end] & 0xc0) == 0x80) --end;
    return (start ? "..." : "") + std::string(text.substr(start, end - start)) + (end < text.size() ? "..." : "");
}

// Split prose without breaking paths, version numbers or UTF-8 code points.
// 切分句子时保留文件路径、版本号和完整 UTF-8 字符。
std::size_t sentence_end(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n') return i + 1;
        if ((c == '.' || c == '?' || c == '!' || c == ';') &&
            i + 1 < text.size() && (text[i + 1] == ' ' || text[i + 1] == '\t')) return i + 1;
        if (static_cast<unsigned char>(c) < 0x80) continue;
        const auto tail = text.substr(i);
        if (tail.starts_with("。") || tail.starts_with("！") || tail.starts_with("？") ||
            tail.starts_with("；")) return i + 3;
    }
    return text.size();
}

struct Candidate {
    int score;
    std::size_t position;
    std::string text;
};

void collect(std::vector<SummaryEntry>& entries, std::uint64_t number, bool user, std::string_view text) {
    std::string cleaned;
    if (!is_text(text) || unsafe_display(text) || text.find('\r') != text.npos) {
        cleaned = clean_output(text);
        text = cleaned;
    }
    std::vector<Candidate> best;
    bool fenced = false;
    std::size_t position = 0;
    while (!text.empty()) {
        auto line = text.substr(0, sentence_end(text));
        text.remove_prefix(line.size());
        const auto first = line.find_first_not_of(" \t\n");
        if (first == line.npos) continue;
        line = line.substr(first, line.find_last_not_of(" \t\n") - first + 1);
        if (line.starts_with("```") || line.starts_with("~~~")) {
            fenced = !fenced;
            continue;
        }
        if (fenced) continue;
        const auto hint = signal(line);
        if (!user && !hint.priority && line.size() > 4 * excerpt_limit) continue;
        const auto score = hint.priority ? hint.priority : (position == 0 ? 1 : 0);
        ++position;
        if (best.size() == per_message && best.back().score > score) continue;
        auto value = excerpt(line, hint.position);
        std::replace(value.begin(), value.end(), '\t', ' ');
        if (std::ranges::find(best, value, &Candidate::text) != best.end()) continue;
        best.push_back({score, position, std::move(value)});
        std::ranges::sort(best, [](const auto& a, const auto& b) {
            return a.score != b.score ? a.score > b.score : a.position > b.position;
        });
        if (best.size() > per_message) best.pop_back();
    }
    std::ranges::sort(best, {}, &Candidate::position);
    for (auto& item : best) {
        std::erase_if(entries, [&](const auto& old) { return old.user == user && old.text == item.text; });
        entries.push_back({number, user, std::move(item.text)});
    }
}

std::string line_for(const SummaryEntry& entry) {
    return "#" + std::to_string(entry.exchange) + (entry.user ? " User  " : " Assistant  ") + entry.text + "\n";
}

// Select by importance and recency, then restore chronology so corrections follow earlier claims.
// 按重要性和新近程度选取，再恢复时间顺序，让修正内容排在先前说法之后。
std::vector<std::size_t> select(const std::vector<SummaryEntry>& entries, std::uint64_t current,
                                std::size_t room, ConversationSummary::LineSize measure = nullptr) {
    std::vector<std::pair<int, std::size_t>> ranks;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const auto age = current - e.exchange;
        int score = signal(e.text).priority + (e.user ? 2 : 0);
        if (age < 2) score += 4;
        else if (e.user && e.exchange == 1) score += 3;
        ranks.emplace_back(score, i);
    }
    std::ranges::sort(ranks, std::greater<>{});
    std::vector<std::size_t> keep;
    for (const auto& rank : ranks) {
        const auto line = line_for(entries[rank.second]);
        const auto size = measure ? measure(line) : line.size();
        if (size > room) continue;
        keep.push_back(rank.second);
        room -= size;
        if (keep.size() == ConversationSummary::max_entries) break;
    }
    std::ranges::sort(keep);
    return keep;
}

} // namespace（匿名命名空间）

void ConversationSummary::add(std::string_view question, std::string_view answer) {
    if (exchanges_ < std::numeric_limits<std::uint64_t>::max()) ++exchanges_;
    collect(entries_, exchanges_, true, question);
    collect(entries_, exchanges_, false, answer);
    std::vector<SummaryEntry> retained;
    for (const auto i : select(entries_, exchanges_, max_bytes)) retained.push_back(std::move(entries_[i]));
    entries_ = std::move(retained);
}

void ConversationSummary::add_exchanges(std::span<const Message> exchanges) {
    if (exchanges.size() % 2 != 0) throw std::invalid_argument("Expected complete exchanges.");
    for (std::size_t i = 0; i < exchanges.size(); i += 2)
        add(exchanges[i].content, exchanges[i + 1].content);
}

std::string ConversationSummary::render(std::size_t limit, LineSize measure) const {
    std::string output;
    if (!measure && limit >= max_bytes) {
        for (const auto& entry : entries_) output += line_for(entry);
    } else {
        for (const auto i : select(entries_, exchanges_, limit, measure)) output += line_for(entries_[i]);
    }
    return output;
}

void ConversationSummary::set_semantic(std::string text, std::uint64_t through) {
    if (!through || through > exchanges_ || text.size() > max_semantic_bytes ||
        text.find_first_not_of(" \t\r\n") == text.npos || !is_text(text) || unsafe_display(text))
        throw std::invalid_argument("Invalid semantic summary.");
    if (text.find('\r') != text.npos) text = clean_output(text);
    semantic_ = std::move(text);
    semantic_through_ = through;
}

ConversationSummary ConversationSummary::restore(std::uint64_t exchanges, std::vector<SummaryEntry> entries,
                                                  std::string semantic, std::uint64_t through) {
    if ((entries.empty() && semantic.empty()) || entries.size() > max_entries)
        throw std::invalid_argument("Invalid summary size.");
    std::uint64_t previous = 0;
    std::size_t bytes = 0;
    for (const auto& e : entries) {
        if (!e.exchange || e.exchange < previous || e.exchange > exchanges || e.text.size() > excerpt_limit ||
            e.text.find_first_not_of(' ') == e.text.npos || e.text.find_first_of("\r\n\t") != e.text.npos ||
            !is_text(e.text) || unsafe_display(e.text))
            throw std::invalid_argument("Invalid summary entry.");
        previous = e.exchange;
        bytes += line_for(e).size();
    }
    if (bytes > max_bytes) throw std::invalid_argument("Summary exceeds the text limit.");
    ConversationSummary summary;
    summary.exchanges_ = exchanges;
    summary.entries_ = std::move(entries);
    if (!semantic.empty() || through) summary.set_semantic(std::move(semantic), through);
    return summary;
}

} // namespace mint（命名空间结束）
