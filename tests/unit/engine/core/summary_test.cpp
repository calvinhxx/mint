#include "core/summary.h"
#include "core/text.h"
#include "support/check.h"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace mint;
using mint::test::check;

void complete_exchanges() {
    auto summary = ConversationSummary::count_only(12);
    const std::vector<Message> batch{{"user", "one"}, {"assistant", "two"}, {"user", "unanswered"}};
    try {
        summary.add_exchanges(batch);
        throw std::logic_error("Accepted an incomplete exchange");
    } catch (const std::invalid_argument&) {}
    check(summary.exchanges() == 12 && summary.empty());
    summary.add_exchanges(std::span(batch).first(2));
    check(summary.exchanges() == 13 && summary.entries().front().exchange == 13);
}

void priorities() {
    ConversationSummary summary;
    std::string background;
    for (int i = 0; i < 200; ++i) background += "Routine update " + std::to_string(i) + ". ";
    summary.add("目标是实现 C++ SDK。必须保留对 macOS 的支持。", background +
                "Decision: use src/api/v2.1/client.cpp. " + background + "下一步验证旧版本兼容性。");
    const auto first = summary.render();
    check(first.find("必须保留") != first.npos && first.find("src/api/v2.1/client.cpp") != first.npos);
    check(first.find("下一步") != first.npos && first.find("Routine update 199") == first.npos);
    for (int i = 0; i < 200; ++i) {
        summary.add("Check " + std::to_string(i), "Result " + std::to_string(i));
        check(summary.entries().size() <= ConversationSummary::max_entries);
        check(summary.render().size() <= ConversationSummary::max_bytes);
    }
    const auto old = summary.render();
    check(summary.exchanges() == 201 && old.find("必须保留") != old.npos);
    check(old.find("Check 199") != old.npos && old.find("Result 199") != old.npos);
    check(old.find("src/api/v2.1/client.cpp") != old.npos);
    summary.add("更正：改为使用 src/client.cpp。", "已完成。");
    const auto latest = summary.render();
    check(latest.find("src/api/v2.1/client.cpp") < latest.find("改为使用"));
    check(latest.find("改为使用") != latest.npos);
    check(summary.render(128).size() <= 128 && summary.render(0).empty());
    check(ConversationSummary::restore(summary.exchanges(), summary.entries()).render() == latest);
}

void boundaries() {
    ConversationSummary summary;
    std::string text;
    for (int i = 0; i < 400; ++i) text += "🌱种子";
    summary.add(text + "必须支持模式 Ω-17" + text, "Check logs\r\n```\nprivate-code\n```\n禁止发布。");
    summary.add("Check logs", "禁止发布。");
    const auto note = summary.render();
    check(is_text(note) && !unsafe_display(note) && note.find("Ω-17") != note.npos);
    check(note.find("private-code") == note.npos && note.find("禁止发布") == note.rfind("禁止发布"));
    for (const auto text_limit : {32u, 63u, 333u, 512u, 4096u}) {
        const auto smaller = summary.render(text_limit);
        check(smaller.size() <= text_limit && is_text(smaller));
    }
    auto reject = [](std::vector<SummaryEntry> entries) {
        try {
            ConversationSummary::restore(2, std::move(entries));
            throw std::logic_error("Invalid persisted summary accepted");
        } catch (const std::invalid_argument&) {}
    };
    reject({});
    reject({{1, true, "hello\nforged"}});
    reject({{1, false, "\x1b[2J"}});
    reject({{2, false, "later"}, {1, true, "earlier"}});
    reject({{3, true, "outside"}});
    reject(std::vector<SummaryEntry>(20, {1, true, std::string(248, 'x')}));
}

void corrections() {
    ConversationSummary summary;
    summary.add("必须使用 A。", "Acknowledged");
    summary.add("更正：改用 B。", "Understood");
    const auto one = summary.render(34);
    check(one.find("改用 B") != one.npos && one.find("使用 A") == one.npos);
    summary.add("Must keep A. Must keep B. Must keep C. Must keep D.", "ok");
    check(summary.render().find("Must keep D") != std::string::npos);
    ConversationSummary escaped;
    escaped.add("Must retain " + std::string(100, '"'), "Decision: keep SDK-18.");
    const auto selected = escaped.render(150, [](std::string_view line) {
        return line.size() + static_cast<std::size_t>(std::ranges::count(line, '"'));
    });
    check(selected.find("SDK-18") != selected.npos && selected.find('"') == selected.npos);
}

void semantic_notes() {
    ConversationSummary summary;
    summary.add("Constraint: use C++20.", "Done");
    const auto original = summary.render();
    summary.set_semantic("方案 🌱\r\n待验证。", 1);
    check(summary.semantic() == "方案 🌱\n待验证。" && summary.semantic_through() == 1);
    check(summary.render() == original);
    summary.add("更正：改用 C++23。", "Updated");
    check(summary.exchanges() == 2 && summary.semantic_through() == 1);
    check(summary.render().find("改用 C++23") != std::string::npos);

    // Reject a bad replacement without losing the last valid note or its cutoff.
    // 拒绝无效替换时，保留上次有效摘要及其覆盖轮次。
    const auto reject = [&](const std::string& text, std::uint64_t through) {
        try {
            summary.set_semantic(text, through);
            throw std::logic_error("Invalid generated note accepted");
        } catch (const std::invalid_argument&) {}
        check(summary.semantic() == "方案 🌱\n待验证。" && summary.semantic_through() == 1);
    };
    reject("valid text", 0);
    reject("valid text", 3);
    reject("", 2);
    reject(" \t\r\n", 2);
    reject(std::string("x\0y", 3), 2);
    reject("\xf0\x9f", 2);
    reject("\x1b[2J", 2);
    reject("unsafe\xe2\x80\xae", 2);
    const std::string exact(ConversationSummary::max_semantic_bytes, 'x');
    reject(exact + "y", 2);
    summary.set_semantic(exact, 2);
    check(summary.semantic() == exact && summary.semantic_through() == 2);
    const auto preserved = summary.render();
    summary.clear_semantic();
    check(summary.semantic().empty() && !summary.semantic_through() && !summary.empty());
    check(summary.render() == preserved);
}
} // namespace（匿名命名空间）

int main() {
    complete_exchanges();
    priorities();
    boundaries();
    corrections();
    semantic_notes();
}
