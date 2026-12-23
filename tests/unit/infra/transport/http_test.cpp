#include "transport/http.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <source_location>
#include <stdexcept>
#include <string_view>

namespace {
void rejected(std::string_view expected, const auto& operation,
                  std::source_location where = std::source_location::current()) {
    const auto error = mint::test::expect_error(operation, where);
    mint::test::check(error.find(expected) != error.npos, error, where);
}
} // namespace（匿名命名空间）

int main() {
    using mint::HttpClient;
    const std::string local = "http://127.0.0.1:1/v1/";
    HttpClient::validate_base_url(local, true);
    HttpClient::validate_base_url("https://example.invalid/v1");
    rejected("loopback", [] { HttpClient::validate_base_url("https://example.invalid", true); });
    rejected("HTTPS", [] { HttpClient::validate_base_url("http://example.invalid"); });
    rejected("base URL", [] { HttpClient::validate_base_url("https://example.invalid/?q=1"); });

    // Preparation and cancellation must finish before a provider reserves tokens or sends bytes.
    // 准备阶段失败或取消时，服务商不应预留 token 或发送数据。
    HttpClient client;
    const auto unexpected = []() -> std::string { throw std::logic_error("Unexpected body generation"); };
    rejected("API path", [&] { client.post_json(local, "//bad", {}, unexpected); });
    rejected("HTTP header", [&] { client.post_json(local, "/a", {"X-Test: a\r\nb"}, unexpected); });
    rejected("query parameter", [&] { client.get_json(local, "/a", {}, {"a&b", "v"}); });
    int polls = 0;
    try {
        client.post_json(local, "/a", {}, unexpected, {}, [&] { return ++polls == 2; });
        throw std::logic_error("Cancellation was ignored");
    } catch (const mint::Cancelled&) {}

    // A failed body factory must release borrowed state before the next operation on this client.
    // 请求体生成失败后，必须在同一客户端处理下一次操作前释放借用的状态。
    rejected("body failed", [&] {
        client.post_json(local, "/b", {}, []() -> std::string { throw std::runtime_error("body failed"); });
    });
    rejected("API path", [&] { client.get_json(local, "/a?b", {}); });
}
