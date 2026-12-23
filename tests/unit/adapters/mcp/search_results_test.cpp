#include "search_results.h"
#include "core/text.h"
#include "support/check.h"

#include <nlohmann/json.hpp>

#include <string>

namespace {
using Json = nlohmann::json;
using mint::mcp_detail::format_search_results;
using mint::test::check;

Json block(const std::string& text) {
    return {{"type", "text"}, {"text", text}};
}
} // namespace（匿名命名空间）

int main() {
    const auto text = Json::array({
        block("Title: Qt 手册\r\nURL: https://example.org/docs?q=1&lang=zh\r\nPublished: N/A\r\n"
              "Highlights:\r\nFirst line\nSecond line\n\nTitle: Next\nURL: https://example.org/2\nText: next"),
        block("Title: Duplicate\nURL: https://example.org/2\nText: duplicate"),
        block("Title: Local\nURL: https://127.0.0.1/test\nHighlights: hidden"),
        block("Title: Credentials\nURL: https://user:pass@example.org/\nText: secret"),
        block("Title: Insecure\nURL: http://example.org/\nText: wrong"),
        block("Title: Third\nURL: https://example.org/3\nText: third\x1b[0m\u202e")
    });
    const auto output = format_search_results({{"content", text}, {"isError", false}});
    check(output.find("untrusted") != output.npos);
    check(output.find("[1] Qt 手册\nURL: https://example.org/docs?q=1&lang=zh") != output.npos);
    check(output.find("First line Second line") != output.npos);
    check(output.find("[2] Next") != output.npos && output.find("Excerpt: next") != output.npos);
    check(output.find("[3] Third") != output.npos && output.find("[4]") == output.npos);
    for (const auto* missing : {"hidden", "secret", "wrong", "duplicate", "127.0.0.1", "pass@"})
        check(output.find(missing) == output.npos);
    check(mint::is_text(output) && !mint::unsafe_display(output));

    // Long titles and excerpts must preserve full links and valid UTF-8 across the whole result.
    // 无论标题和摘要有多长，所有结果都必须保留完整链接和有效 UTF-8。
    std::string long_text;
    for (int i = 0; i < 500; ++i) long_text += "🌱";
    auto list = Json::array();
    for (int i = 1; i <= 5; ++i) {
        list.push_back({{"title", long_text}, {"url", "https://example.org/page" + std::to_string(i)},
                        {"highlights", Json::array({long_text})}});
    }
    const auto bounded = format_search_results({{"structuredContent", {{"results", list}}}});
    check(bounded.size() <= 4096 && mint::is_text(bounded));
    check(bounded.find("https://example.org/page4\n") != bounded.npos);
    check(bounded.find("page5") == bounded.npos);

    const auto empty = format_search_results({{"content", Json::array()}});
    check(!empty.empty() && empty.size() < 100);
    check(format_search_results({{"content", Json::array({block("private diagnostic")})}}) == empty);
    for (const auto& error : {Json{{"content", "private diagnostic"}},
                              Json{{"isError", true}, {"content", text}}, Json::object()}) {
        const auto message = mint::test::expect_error([&] { static_cast<void>(format_search_results(error)); });
        check(message.size() < 100 && message.find("private") == message.npos);
    }
}
