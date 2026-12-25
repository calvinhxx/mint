#include "transport/http.h"
#include "transfer.h"
#include "windows_proxy.h"
#include "core/cancellation.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

using http::Endpoint;
using http::Method;
using http::TransferOptions;

constexpr std::size_t mib = 1024 * 1024;
constexpr TransferOptions inference_limits{Method::Post, 15, 120, 16 * mib, "API response", 1, 90};
constexpr TransferOptions page_limits{Method::Get, 4, 8, 2 * mib, "JSON page"};
constexpr TransferOptions download_limits{Method::Get, 4, 12, 16 * mib};
constexpr TransferOptions probe_limits{Method::Head, 4, 8, 16 * mib};

struct CurlRuntime {
    CurlRuntime() {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
            throw std::runtime_error("Cannot initialize libcurl");
    }
    ~CurlRuntime() { curl_global_cleanup(); }
};

void initialize_curl() {
    static CurlRuntime runtime;
}

std::string part(CURLU* url, CURLUPart field) {
    char* raw = nullptr;
    if (curl_url_get(url, field, &raw, 0) != CURLUE_OK)
        throw std::runtime_error("Invalid API base URL");
    std::unique_ptr<char, decltype(&curl_free)> value(raw, curl_free);
    return value.get();
}

std::string to_lower_ascii(std::string_view input) {
    std::string out(input);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return out;
}

bool parse_ipv4(std::string_view host, std::array<unsigned int, 4>& octets) noexcept {
    std::size_t pos = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const auto dot = host.find('.', pos);
        if ((i < 3 && dot == host.npos) || (i == 3 && dot != host.npos)) return false;
        const auto piece = host.substr(pos, dot == host.npos ? host.size() - pos : dot - pos);
        if (piece.empty() || piece.size() > 3 || (piece.size() > 1 && piece.front() == '0')) return false;
        unsigned int value = 0;
        const auto [ptr, ec] = std::from_chars(piece.data(), piece.data() + piece.size(), value);
        if (ec != std::errc{} || ptr != piece.data() + piece.size() || value > 255) return false;
        octets[i] = value;
        pos = dot + 1;
    }
    return true;
}

bool is_loopback_host(std::string_view raw_host) noexcept {
    const auto host = to_lower_ascii(raw_host);
    if (host == "localhost" || host == "[::1]") return true;
    std::array<unsigned int, 4> ip{};
    return parse_ipv4(host, ip) && ip[0] == 127;
}

bool has_proxy_env() noexcept {
    for (const char* name : {"https_proxy", "HTTPS_PROXY", "http_proxy", "HTTP_PROXY", "all_proxy", "ALL_PROXY"}) {
        if (const auto* value = std::getenv(name); value && *value) return true;
    }
    return false;
}

bool is_allowed_text_type(std::string_view ct) noexcept {
    return ct.empty() || ct.starts_with("text/") ||
           ct == "application/json" || ct == "application/xml" ||
           ct == "application/xhtml+xml" || ct == "application/javascript" ||
           ct.ends_with("+json") || ct.ends_with("+xml");
}

Endpoint full_url_endpoint(const std::string& full_url, const char* label) {
    initialize_curl();
    if (full_url.empty() || full_url.find('#') != full_url.npos)
        throw std::runtime_error(std::string("Invalid ") + label + " URL.");
    for (const char raw : full_url) {
        const auto ch = static_cast<unsigned char>(raw);
        if (ch <= 0x20u || ch == 0x7fu)
            throw std::runtime_error(std::string("Invalid ") + label + " URL.");
    }
    http::Url url(curl_url(), curl_url_cleanup);
    if (!url || curl_url_set(url.get(), CURLUPART_URL, full_url.c_str(), CURLU_DISALLOW_USER) != CURLUE_OK)
        throw std::runtime_error(std::string("Invalid ") + label + " URL.");
    const auto scheme = to_lower_ascii(part(url.get(), CURLUPART_SCHEME));
    if (scheme != "https" && scheme != "http")
        throw std::runtime_error(std::string("Only HTTP(S) URLs are allowed for ") + label + ".");
    const auto host = part(url.get(), CURLUPART_HOST);
    const bool local = is_loopback_host(host);
    return {std::move(url), local};
}

Endpoint public_text_endpoint(const std::string& full_url, bool allow_loopback) {
    auto target = full_url_endpoint(full_url, "web_fetch");
    if (allow_loopback && target.local) return target;
    if (http::is_blocked_private_host(part(target.url.get(), CURLUPART_HOST)))
        throw std::runtime_error("Blocked private or local address in web_fetch URL.");
    if (to_lower_ascii(part(target.url.get(), CURLUPART_SCHEME)) != "https")
        throw std::runtime_error("web_fetch requires an HTTPS URL.");
    return target;
}

Endpoint endpoint(const std::string& base, const std::string& path, bool resolve_proxy = true) {
    initialize_curl();
    http::Url url(curl_url(), curl_url_cleanup);
    if (!url || base.find('\0') != std::string::npos || base.find_first_of("?# \t\r\n") != std::string::npos ||
        curl_url_set(url.get(), CURLUPART_URL, base.c_str(), CURLU_DISALLOW_USER) != CURLUE_OK)
        throw std::runtime_error("Invalid API base URL");

    const auto host = part(url.get(), CURLUPART_HOST);
    const auto scheme = part(url.get(), CURLUPART_SCHEME);
    const bool local = host == "127.0.0.1" || host == "[::1]" || curl_strequal(host.c_str(), "localhost");
    if (scheme != "https" && !(local && scheme == "http"))
        throw std::runtime_error("Use HTTPS or a local test server for the API base URL.");

    if (!path.starts_with('/') || path.starts_with("//") || path.find_first_of("?# \t\r\n") != path.npos ||
        path.find('\0') != path.npos) throw std::runtime_error("Invalid API path");
    auto prefix = part(url.get(), CURLUPART_PATH);
    while (prefix.ends_with('/')) prefix.pop_back();
    if (curl_url_set(url.get(), CURLUPART_PATH, (prefix + path).c_str(), 0) != CURLUE_OK)
        throw std::runtime_error("Invalid API path");
    std::string proxy;
    if (resolve_proxy && !local && !has_proxy_env())
        proxy = http::windows_local_proxy(host);
    return {std::move(url), local, std::move(proxy)};
}

void set_query(CURL* curl, const Endpoint& target, QueryParameter query) {
    if (!query.value.empty()) {
        if (query.name.empty() || query.name.size() > 128 || query.value.size() > page_limits.max_bytes ||
            query.name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
                std::string_view::npos)
            throw std::runtime_error("Invalid query parameter");
        std::unique_ptr<char, decltype(&curl_free)> escaped(
            curl_easy_escape(curl, query.value.data(), static_cast<int>(query.value.size())), curl_free);
        if (!escaped) throw std::runtime_error("Cannot encode query parameter");
        const auto value = std::string(query.name) + "=" + escaped.get();
        if (curl_url_set(target.url.get(), CURLUPART_QUERY, value.c_str(), 0) != CURLUE_OK)
            throw std::runtime_error("Invalid query parameter");
    }
}

const char* presence(const char* lower, const char* upper) {
    const auto* value = std::getenv(lower);
    if (!value || !*value) value = std::getenv(upper);
    return value && *value ? "set" : "unset";
}

auto request_headers(const char* initial, const std::vector<std::string>& extra, bool suppress_expect = false) {
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
        curl_slist_append(nullptr, initial), curl_slist_free_all);
    if (!headers) throw std::runtime_error("Cannot create HTTP headers");
    if (suppress_expect && !curl_slist_append(headers.get(), "Expect:"))
        throw std::runtime_error("Cannot create HTTP headers");
    for (const auto& header : extra) {
        if (header.find_first_of("\r\n") != header.npos || header.find('\0') != header.npos)
            throw std::runtime_error("Invalid HTTP header");
        if (!curl_slist_append(headers.get(), header.c_str()))
            throw std::runtime_error("Cannot create HTTP headers");
    }
    return headers;
}

} // namespace（匿名命名空间）

// Keep libcurl types and its global lifetime inside the transport implementation.
// libcurl 类型和全局生命周期仅由传输模块的实现管理。
struct HttpClient::Handle {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl{curl_easy_init(), curl_easy_cleanup};
};

HttpClient::HttpClient() {
    initialize_curl();
    handle_ = std::make_unique<Handle>();
    if (!handle_->curl) throw std::runtime_error("Cannot initialize HTTP client");
}

HttpClient::~HttpClient() = default;

void HttpClient::validate_base_url(const std::string& base_url, bool local_only) {
    const auto target = endpoint(base_url, "/", false);
    if (local_only && !target.local)
        throw std::runtime_error("This request requires a loopback API endpoint.");
}

std::string HttpClient::diagnose(const std::string& base_url, bool network,
                                 const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    const auto target = endpoint(base_url, "/");
    std::string status = part(target.url.get(), CURLUPART_SCHEME) == "https" ? "HTTPS" : "HTTP";
    if (target.local) status += " (loopback proxy bypass)";
    if (!target.proxy.empty()) status += " (Windows local proxy available)";
    status += std::string("  HTTPS_PROXY=") + presence("https_proxy", "HTTPS_PROXY") +
              " ALL_PROXY=" + presence("all_proxy", "ALL_PROXY") +
              " NO_PROXY=" + presence("no_proxy", "NO_PROXY");
    if (const auto* info = curl_version_info(CURLVERSION_NOW)) {
        status += "\nHTTP runtime  libcurl ";
        status += info->version ? info->version : "unknown";
        status += "  TLS ";
        status += info->ssl_version ? info->ssl_version : "unavailable";
    }
    status += "\nInference limits (connect " + std::to_string(inference_limits.connect) +
              "s, total " + std::to_string(inference_limits.total) + "s).";
    if (!network) return status;

    // Use a fresh handle for one HEAD without provider headers, credentials or request data.
    // 使用独立连接发送一次 HEAD，不携带服务商请求头、密钥或请求数据。
    HttpClient probe;
    const auto start = std::chrono::steady_clock::now();
    HttpResponse response;
    try {
        response = http::perform(probe.handle_->curl.get(), target, cancelled, probe_limits);
    } catch (const Cancelled&) {
        throw;
    } catch (const std::runtime_error& error) {
        std::string detail = status + "\nHEAD failed. " + error.what();
        if (!target.local && std::getenv("WSL_DISTRO_NAME"))
            detail += "\nIn WSL, check HTTPS_PROXY and wslinfo --networking-mode. "
                      "Windows loopback proxies need mirrored networking with autoProxy=true (or HTTPS_PROXY).";
        throw std::runtime_error(std::move(detail));
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    return status + "\nHEAD HTTP " + std::to_string(response.status) + " in " +
           std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()) +
           " ms. HTTP response received. Key and model access not checked.";
}

HttpResponse HttpClient::get_public_json(const std::string& base_url, const std::string& path,
                                         const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    const auto target = endpoint(base_url, path);
    const auto headers = request_headers("Accept: application/json", {});
    HttpClient client;
    return http::perform(client.handle_->curl.get(), target, cancelled, download_limits, headers.get());
}

void HttpClient::validate_public_url(const std::string& full_url, bool allow_loopback) {
    static_cast<void>(public_text_endpoint(full_url, allow_loopback));
}

HttpResponse HttpClient::fetch_public_text(const std::string& full_url, std::size_t max_bytes,
                                           const std::function<bool()>& cancelled,
                                           bool allow_loopback) {
    check_cancelled(cancelled);
    const auto headers = request_headers("Accept: text/plain, text/markdown, text/html, application/json;q=0.9", {});
    const bool proxied = has_proxy_env();
    HttpClient client;
    std::string current_url = full_url;
    constexpr int max_redirects = 5;
    for (int hop = 0;; ++hop) {
        check_cancelled(cancelled);
        const auto target = public_text_endpoint(current_url, allow_loopback);
        TransferOptions limits{Method::Get, 8, 15, max_bytes, "web_fetch response"};
        // Verify resolved peer IP when connecting directly to public hosts to block DNS rebinding.
        // 直连公网主机时校验解析后的对端 IP，防止 DNS 重绑定绕过。
        limits.verify_public_peer_ip = !(allow_loopback && target.local) && !proxied;
        std::string location;
        auto response = http::perform(client.handle_->curl.get(), target, cancelled, limits,
                                      headers.get(), {}, {}, &location);
        const bool redirect = response.status == 301 || response.status == 302 ||
                              response.status == 303 || response.status == 307 ||
                              response.status == 308;
        if (!redirect) {
            if (!is_allowed_text_type(response.content_type))
                throw std::runtime_error("web_fetch rejected non-text content type: " + response.content_type);
            return response;
        }
        if (hop >= max_redirects)
            throw std::runtime_error("web_fetch exceeded maximum redirect limit (5).");
        if (location.empty())
            throw std::runtime_error("web_fetch received a redirect without a valid Location header.");
        http::Url resolved(curl_url_dup(target.url.get()), curl_url_cleanup);
        if (!resolved || curl_url_set(resolved.get(), CURLUPART_URL, location.c_str(), 0) != CURLUE_OK)
            throw std::runtime_error("web_fetch received an invalid redirect URL.");
        char* raw = nullptr;
        if (curl_url_get(resolved.get(), CURLUPART_URL, &raw, 0) != CURLUE_OK || !raw)
            throw std::runtime_error("web_fetch received an invalid redirect URL.");
        std::unique_ptr<char, decltype(&curl_free)> next(raw, curl_free);
        current_url = next.get();
    }
}

HttpResponse HttpClient::post_mcp(const std::string& full_url,
                                  const std::vector<std::string>& extra_headers,
                                  const std::string& body,
                                  std::chrono::milliseconds timeout,
                                  const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    const auto target = full_url_endpoint(full_url, "MCP");
    const auto scheme = to_lower_ascii(part(target.url.get(), CURLUPART_SCHEME));
    if (scheme != "https" && !(target.local && scheme == "http"))
        throw std::runtime_error("MCP HTTP endpoint must use HTTPS or a loopback HTTP URL.");
    std::vector<std::string> all_headers;
    all_headers.reserve(extra_headers.size() + 1);
    all_headers.emplace_back("Accept: application/json, text/event-stream");
    for (const auto& header : extra_headers) all_headers.push_back(header);
    const auto headers = request_headers("Content-Type: application/json", all_headers, true);
    const auto seconds = std::clamp<long>(
        static_cast<long>((timeout.count() + 999) / 1000), 1L, 60L);
    const TransferOptions limits{Method::Post, std::min(seconds, 10L), seconds, 4 * mib, "MCP response"};
    return http::perform(handle_->curl.get(), target, cancelled, limits, headers.get(),
                         [&body] { return body; });
}

HttpResponse HttpClient::get_json(const std::string& base_url, const std::string& path,
                                  const std::vector<std::string>& extra_headers, QueryParameter query,
                                  const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    const auto target = endpoint(base_url, path);
    auto* curl = handle_->curl.get();
    set_query(curl, target, query);
    const auto headers = request_headers("Accept: application/json", extra_headers);
    return http::perform(curl, target, cancelled, page_limits, headers.get());
}

HttpResponse HttpClient::post_json(const std::string& base_url, const std::string& path,
                                   const std::vector<std::string>& extra_headers,
                                   const std::function<std::string()>& make_body,
                                   const StreamReceiver& on_stream,
                                   const std::function<bool()>& cancelled, QueryParameter query) {
    check_cancelled(cancelled);
    const auto target = endpoint(base_url, path);
    set_query(handle_->curl.get(), target, query);
    const auto headers = request_headers("Content-Type: application/json", extra_headers, true);
    auto limits = inference_limits;
    // Streaming relies on the low-speed idle limit instead of cutting off long active generations.
    // 流式响应依赖低速空闲超时，避免中断持续输出的长回复。
    if (on_stream) limits.total = 0;
    return http::perform(handle_->curl.get(), target, cancelled, limits, headers.get(), make_body, on_stream);
}

} // namespace mint（命名空间结束）
