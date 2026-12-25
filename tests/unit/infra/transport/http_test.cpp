#include "transport/http.h"
#include "http/windows_proxy.h"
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
#ifdef _WIN32
    using mint::http::select_windows_proxy;
    using mint::test::check;
    constexpr auto host = "api.openai.com";
    constexpr auto proxy = L"127.0.0.1:7890";
    check(select_windows_proxy(host, proxy, L"<local>;localhost;127.*") == "http://127.0.0.1:7890");
    check(select_windows_proxy("generativelanguage.googleapis.com", L"[::1]:443", L"") == "http://[::1]:443");
    for (const auto* rule : {L"*", L"*.openai.com", L"localhost;API.OPENAI.COM", L"api.openai.com:443",
                             L"https://api.openai.com", L"127.*; *.openai.com:443"})
        check(select_windows_proxy(host, proxy, rule).empty());
    for (const auto* spec : {L"127.0.0.1:0", L"localhost:65536", L"localhost:1/path", L"user@localhost:123",
                             L"127.0.0.1:abc", L"example.org:3128", L"http=127.0.0.1:80;https=127.0.0.1:443"})
        check(select_windows_proxy(host, spec, L"").empty());
    check(select_windows_proxy("api.openai.com.example.org", proxy, L"").empty());
    check(select_windows_proxy("127.0.0.1", proxy, L"").empty());
#endif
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
