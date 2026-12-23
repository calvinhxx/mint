#include "model_picker.h"
#include "core/text.h"
#include "inference/model_catalog.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <map>

namespace mint {
namespace {

// Recognize calendar dates for display only, independently of the registry's pricing aliases.
// 仅为展示识别日历日期，与注册表的定价别名相互独立。
std::string_view family(std::string_view id) {
    const auto number = [](std::string_view part) {
        unsigned value = 0;
        const auto* end = part.data() + part.size();
        const auto result = std::from_chars(part.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end ? value : 0u;
    };
    for (const std::size_t length : {10u, 8u}) {
        if (id.size() <= length + 1 || id[id.size() - length - 1] != '-') continue;
        const auto date = id.substr(id.size() - length);
        const bool dashed = length == 10;
        if (dashed && (date[4] != '-' || date[7] != '-')) continue;
        const auto year = number(date.substr(0, 4));
        const auto month = number(date.substr(dashed ? 5 : 4, 2));
        const auto day = number(date.substr(length - 2));
        const std::chrono::year_month_day value{std::chrono::year(static_cast<int>(year)),
                                                std::chrono::month(month), std::chrono::day(day)};
        if (year >= 1900 && value.ok())
            return id.substr(0, id.size() - length - 1);
    }
    return id;
}

std::string lower(std::string_view value) {
    std::string text(value);
    for (char& c : text)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}

std::string compact(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const char c : value)
        if (c != '-' && c != '.' && c != '_' && c != '/') result += c;
    return result;
}

bool matches(std::string_view id, std::string_view query) {
    if (query.empty()) return true;
    const auto name = lower(id);
    while (!query.empty()) {
        const auto split = query.find(' ');
        const auto term = query.substr(0, split);
        if (name.find(term) == name.npos) {
            const auto key = compact(term);
            if (key.empty() || compact(name).find(key) == name.npos) return false;
        }
        if (split == query.npos) break;
        query.remove_prefix(split + 1);
    }
    return true;
}

} // namespace（匿名命名空间）

SearchPicker::SearchPicker(std::span<const std::string> labels, std::size_t initial)
    : labels_(labels), initial_(initial) {
    rebuild();
}

ModelPicker::ModelPicker(const Entries& entries, std::string_view current) {
    current_ = current;
    std::map<std::string_view, std::size_t> positions;
    for (const auto* item : entries) {
        const auto name = family(item->id);
        const auto [it, inserted] = positions.emplace(name, groups_.size());
        if (inserted) groups_.push_back({name, {}});
        groups_[it->second].members.push_back(item);
    }
    for (auto& group : groups_) {
        // Prefer a real undated ID. If the provider only returns snapshots, keep the newest first.
        // 优先使用真实的无日期 ID。若服务商仅返回快照，则将最新快照排在首位。
        const auto order = [&](std::string_view id) {
            if (id == group.name) return 100'000'000;
            int date = 0;
            for (const auto ch : id.substr(group.name.size() + 1))
                if (ch != '-') date = date * 10 + (ch - '0');
            return date;
        };
        std::stable_sort(group.members.begin(), group.members.end(), [&](const auto* a, const auto* b) {
            return order(a->id) > order(b->id);
        });
    }
    rebuild();
}

void SearchPicker::rebuild() {
    rows_.clear();
    cursor_ = 0;
    const auto first = query_.find_first_not_of(' ');
    const auto query = first == query_.npos ? std::string{} :
                       lower(std::string_view(query_).substr(first, query_.find_last_not_of(' ') - first + 1));
    filter(query);
}

void SearchPicker::filter(std::string_view query) {
    for (std::size_t i = 0; i < labels_.size(); ++i) {
        if (!matches(labels_[i], query)) continue;
        if (query.empty() && initial_ == i) cursor_ = rows_.size();
        rows_.push_back({nullptr, i});
    }
}

void ModelPicker::filter(std::string_view query) {
    for (std::size_t i = 0; i < groups_.size(); ++i) {
        const auto& group = groups_[i];
        const auto& members = group.members;
        const bool whole = matches(group.name, query);
        if (whole && !group.expanded) {
            const auto* item = members.front();
            if (query.empty())
                for (const auto* member : members)
                    if (member->id == current_) item = member;
            rows_.push_back({item, i, members.size() - 1});
        } else {
            // A date in the query can reveal a hidden snapshot without expanding unrelated groups.
            // 搜索日期可直接显示隐藏快照，无需展开无关的分组。
            for (const auto* member : members) {
                if (!whole && !matches(member->id, query)) continue;
                const bool parent = whole && member == members.front();
                rows_.push_back({member, i, parent ? members.size() - 1 : 0, parent, whole && !parent});
            }
        }
    }
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        const auto& id = rows_[i].entry->id;
        if (query.empty() ? id == current_ : lower(id) == query) {
            cursor_ = i;
            break;
        }
    }
}

void SearchPicker::append(std::string_view text) {
    if (text.empty() || text.size() > 256 - query_.size() || !is_text(text) ||
        text.find_first_of("\t\r\n") != text.npos || unsafe_display(text)) return;
    query_ += text;
    rebuild();
}

void SearchPicker::backspace() {
    if (query_.empty()) return;
    auto pos = query_.size() - 1;
    while (pos && (static_cast<unsigned char>(query_[pos]) & 0xc0) == 0x80) --pos;
    query_.resize(pos);
    rebuild();
}

void SearchPicker::clear() {
    query_.clear();
    rebuild();
}

void SearchPicker::move(int delta) {
    if (rows_.empty()) return;
    if (cursor_ == 0 && delta == -1) return end();
    if (cursor_ == rows_.size() - 1 && delta == 1) return home();
    const auto target = static_cast<long long>(cursor_) + delta;
    cursor_ = static_cast<std::size_t>(std::clamp(target, 0LL, static_cast<long long>(rows_.size() - 1)));
}

void ModelPicker::expand(bool open) {
    if (rows_.empty()) return;
    const auto row = rows_[cursor_];
    if (!row.extra && !row.child) return;
    auto& group = groups_[row.group];
    if (group.expanded == open) return;
    group.expanded = open;
    rebuild();
    for (std::size_t i = 0; i < rows_.size(); ++i)
        if (rows_[i].group == row.group && (!open || rows_[i].entry == row.entry)) {
            cursor_ = i;
            break;
        }
}

} // namespace mint（命名空间结束）
