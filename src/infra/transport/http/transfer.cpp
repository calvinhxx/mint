#include "transfer.h"
#include "core/cancellation.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <exception>
#include <limits>
#include <string_view>

namespace mint::http {
namespace {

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

bool looks_like_numeric_ipv4(std::string_view host) noexcept {
    if (host.empty()) return false;
    std::size_t pos = 0;
    while (pos < host.size()) {
        const auto dot = host.find('.', pos);
        const auto label = host.substr(pos, dot == host.npos ? host.size() - pos : dot - pos);
        if (label.empty()) return false;
        if (label.starts_with("0x") || label.starts_with("0X")) {
            if (label.size() == 2) return false;
            for (const char ch : label.substr(2)) {
                if (!std::isxdigit(static_cast<unsigned char>(ch))) return false;
            }
        } else {
            for (const char ch : label) {
                if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
            }
        }
        if (dot == host.npos) break;
        pos = dot + 1;
    }
    return true;
}

bool parse_ipv6_groups(std::string_view literal, std::array<std::uint16_t, 8>& groups) noexcept {
    groups.fill(0);
    if (literal.empty() || literal.find('%') != literal.npos) return false;
    const auto dcolon = literal.find("::");
    auto parse_side = [](std::string_view piece, std::array<std::uint16_t, 8>& out, std::size_t& count) noexcept {
        count = 0;
        if (piece.empty()) return true;
        std::size_t pos = 0;
        while (pos <= piece.size()) {
            const auto colon = piece.find(':', pos);
            const auto token = piece.substr(pos, colon == piece.npos ? piece.size() - pos : colon - pos);
            if (token.empty() || token.size() > 4 || count >= 8) return false;
            unsigned int value = 0;
            const auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), value, 16);
            if (ec != std::errc{} || ptr != token.data() + token.size() || value > 0xffffu) return false;
            out[count++] = static_cast<std::uint16_t>(value);
            if (colon == piece.npos) break;
            pos = colon + 1;
        }
        return true;
    };
    if (dcolon != literal.npos) {
        if (literal.find("::", dcolon + 2) != literal.npos) return false;
        std::array<std::uint16_t, 8> left{};
        std::array<std::uint16_t, 8> right{};
        std::size_t left_count = 0;
        std::size_t right_count = 0;
        if (!parse_side(literal.substr(0, dcolon), left, left_count) ||
            !parse_side(literal.substr(dcolon + 2), right, right_count) ||
            left_count + right_count >= 8) return false;
        for (std::size_t i = 0; i < left_count; ++i) groups[i] = left[i];
        const auto start = 8 - right_count;
        for (std::size_t i = 0; i < right_count; ++i) groups[start + i] = right[i];
        return true;
    }
    std::size_t count = 0;
    return parse_side(literal, groups, count) && count == 8;
}

// A socket can time out before libcurl's deadline. Report elapsed time separately.
// 套接字可能在 libcurl 的截止时间前超时，实际耗时和配置上限需分别显示。
std::string timeout_message(CURL* curl, const char* phase, long limit, long idle_limit = 0) {
    std::string text = std::string("API ") + phase + " timed out";
    curl_off_t micros = 0;
    if (curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME_T, &micros) == CURLE_OK && micros > 0) {
        const auto ms = micros / 1000;
        text += " after " + std::to_string(ms / 1000) + "." + std::to_string(1000 + ms % 1000).substr(1) + "s";
    }
    if (limit == 0 && std::string_view(phase) == "request" && idle_limit > 0)
        return text + " (idle limit " + std::to_string(idle_limit) + "s). ";
    return text + " (limit " + std::to_string(limit) + "s). ";
}

// Only report fixed descriptions and numeric codes. Raw libcurl diagnostics may contain URLs.
// 只报告固定说明和数字状态码。libcurl 的原始诊断信息可能含有网址。
std::string failure(CURL* curl, CURLcode result, const TransferOptions& limits, bool connected) {
    long proxy_status = 0;
    if (curl_easy_getinfo(curl, CURLINFO_HTTP_CONNECTCODE, &proxy_status) == CURLE_OK && proxy_status >= 300)
        return "Proxy tunnel failed (HTTP " + std::to_string(proxy_status) + "). Check proxy access.";
    switch (result) {
    case CURLE_COULDNT_RESOLVE_PROXY:
        return "Proxy DNS lookup failed. Check HTTPS_PROXY and ALL_PROXY.";
    case CURLE_COULDNT_RESOLVE_HOST:
        return "API DNS lookup failed. Check the API hostname and DNS settings.";
    case CURLE_COULDNT_CONNECT:
        return "API connection failed. Check the server, port and proxy settings.";
#if LIBCURL_VERSION_NUM >= 0x074900
    case CURLE_PROXY:
        return "Proxy handshake failed. Check the proxy protocol and credentials.";
#endif
    case CURLE_PEER_FAILED_VERIFICATION:
        return "TLS certificate verification failed. Check the API hostname and trusted roots.";
    case CURLE_SSL_CACERT_BADFILE:
        return "TLS trust store unavailable. Check the CA certificate bundle.";
    case CURLE_SSL_CONNECT_ERROR:
        return "TLS handshake failed. Check TLS support and proxy settings.";
    case CURLE_OPERATION_TIMEDOUT: {
#if LIBCURL_VERSION_NUM < 0x075000
        // Older libcurl versions lack a callback after the handshake.
        // 旧版 libcurl 没有握手完成后的回调。
        curl_off_t ready = 0;
        connected = curl_easy_getinfo(curl, CURLINFO_PRETRANSFER_TIME_T, &ready) == CURLE_OK && ready > 0;
#endif
        if (!connected) {
            const auto prefix = timeout_message(curl, "connection", limits.connect);
            curl_off_t elapsed = 0;
            if (curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME_T, &elapsed) == CURLE_OK && elapsed > 0)
                return prefix + "TCP connected. Check the proxy tunnel and TLS handshake.";
            if (curl_easy_getinfo(curl, CURLINFO_NAMELOOKUP_TIME_T, &elapsed) == CURLE_OK && elapsed > 0)
                return prefix + "Name lookup finished. Check the server port and proxy connection.";
            return prefix + "Check DNS, proxy and TLS settings.";
        }
        return timeout_message(curl, "request", limits.total, limits.low_speed_time) +
               "The connection was established but the transfer did not finish.";
    }
    default:
        return std::string("API connection failed. ") + curl_easy_strerror(result);
    }
}

bool is_event_stream(CURL* curl) {
    char* type = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &type) != CURLE_OK || !type) return false;
    std::string_view media(type);
    media = media.substr(0, media.find(';'));
    while (media.starts_with(' ') || media.starts_with('\t')) media.remove_prefix(1);
    while (media.ends_with(' ') || media.ends_with('\t')) media.remove_suffix(1);
    constexpr std::string_view expected = "text/event-stream";
    return media.size() == expected.size() && curl_strnequal(media.data(), expected.data(), media.size());
}

std::string media_type(CURL* curl) {
    char* type = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &type) != CURLE_OK || !type) return {};
    std::string_view media(type);
    media = media.substr(0, media.find(';'));
    while (!media.empty() && (media.front() == ' ' || media.front() == '\t')) media.remove_prefix(1);
    while (!media.empty() && (media.back() == ' ' || media.back() == '\t')) media.remove_suffix(1);
    std::string out(media);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return out;
}

bool header_equals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    return curl_strnequal(a.data(), b.data(), a.size()) != 0;
}

std::string_view trim_ows(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return value;
}

struct ResponseSink {
    CURL* curl;
    HttpResponse& response;
    const HttpClient::StreamReceiver& on_stream;
    const std::function<bool()>& cancelled;
    std::size_t max_bytes;
    std::string* redirect_location = nullptr;
    bool verify_public_peer_ip = false;
    bool blocked_peer_ip = false;
    bool connected = false;
    std::exception_ptr error{};
    std::size_t received = 0;
    std::size_t content_length = 0;
    bool retry_after_ms_explicit = false;
    bool oversized = false;
    using Clock = std::chrono::steady_clock;
    Clock::time_point finish_by = Clock::time_point::max();
    bool stopped_after_completion = false;

    void read_headers() {
        if (curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status) != CURLE_OK)
            throw std::runtime_error("Missing HTTP response status");
        response.content_type = media_type(curl);
        response.event_stream = on_stream && response.status == 200 && is_event_stream(curl);
        if (!response.event_stream && content_length > 0 && content_length <= max_bytes)
            response.body.reserve(content_length);
    }
};

std::size_t receive_header(char* data, std::size_t size, std::size_t count, void* output) noexcept {
    auto& sink = *static_cast<ResponseSink*>(output);
    if (!size || !count) return 0;
    if (count > std::numeric_limits<std::size_t>::max() / size) return 0;
    const auto bytes = size * count;
    std::string_view line(data, bytes);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    // Reset per-response header state across proxy CONNECT and 100-Continue status lines.
    // 在代理 CONNECT 或 100-Continue 响应切换时重置当前响应头状态。
    if (line.starts_with("HTTP/")) {
        sink.response.retry_after_seconds.reset();
        sink.response.retry_after_ms.reset();
        sink.retry_after_ms_explicit = false;
        sink.response.mcp_session_id.clear();
        sink.response.request_id.clear();
        if (sink.redirect_location) sink.redirect_location->clear();
        sink.content_length = 0;
        return bytes;
    }
    const auto colon = line.find(':');
    if (colon == line.npos) return bytes;
    const auto name = trim_ows(line.substr(0, colon));
    const auto value = trim_ows(line.substr(colon + 1));
    if (header_equals(name, "retry-after-ms")) {
        long ms = 0;
        const auto* end = value.data() + value.size();
        const auto [ptr, ec] = std::from_chars(value.data(), end, ms);
        if (ec == std::errc{} && ptr == end && ms >= 0) {
            const auto clamped = std::min(ms, 60000L);
            sink.response.retry_after_ms = clamped;
            sink.response.retry_after_seconds = (clamped + 999L) / 1000L;
            sink.retry_after_ms_explicit = true;
        }
    } else if (header_equals(name, "Retry-After")) {
        if (!sink.retry_after_ms_explicit) {
            long seconds = 0;
            const auto* end = value.data() + value.size();
            const auto [ptr, ec] = std::from_chars(value.data(), end, seconds);
            if (ec == std::errc{} && ptr == end && seconds >= 0) {
                const auto clamped = std::min(seconds, 60L);
                sink.response.retry_after_seconds = clamped;
                sink.response.retry_after_ms = clamped * 1000L;
            } else if (!value.empty() && value.size() <= 64) {
                // Support RFC 9110 HTTP-date Retry-After values, bounded to 60s.
                // 支持 RFC 9110 HTTP-date 格式的 Retry-After，上限 60 秒。
                const std::string date_text(value);
                const std::time_t parsed = curl_getdate(date_text.c_str(), nullptr);
                if (parsed != static_cast<std::time_t>(-1)) {
                    const std::time_t now = std::time(nullptr);
                    const long delta = parsed > now ? static_cast<long>(std::min<std::time_t>(parsed - now, 60)) : 0L;
                    sink.response.retry_after_seconds = delta;
                    sink.response.retry_after_ms = delta * 1000L;
                }
            }
        }
    } else if (header_equals(name, "Content-Length")) {
        std::size_t length = 0;
        const auto* end = value.data() + value.size();
        const auto [ptr, ec] = std::from_chars(value.data(), end, length);
        if (ec == std::errc{} && ptr == end && length <= sink.max_bytes)
            sink.content_length = length;
    } else if (header_equals(name, "Mcp-Session-Id")) {
        const bool clean = value.size() <= 512 &&
            std::ranges::all_of(value, [](unsigned char ch) { return ch >= 0x20u && ch != 0x7fu; });
        if (clean) sink.response.mcp_session_id.assign(value);
    } else if (header_equals(name, "x-request-id") || header_equals(name, "request-id") ||
               header_equals(name, "anthropic-request-id")) {
        const bool clean = !value.empty() && value.size() <= 128 &&
            std::ranges::all_of(value, [](unsigned char ch) { return ch >= 0x21u && ch <= 0x7eu; });
        if (clean) sink.response.request_id.assign(value);
    } else if (sink.redirect_location && header_equals(name, "Location")) {
        const bool clean = !value.empty() && value.size() <= 4096 &&
            std::ranges::all_of(value, [](unsigned char ch) { return ch >= 0x21u && ch <= 0x7eu; });
        if (clean) sink.redirect_location->assign(value);
    }
    return bytes;
}

// libcurl polls progress even while waiting for the first byte.
// 即使还在等待首个字节，libcurl 也会定期调用进度回调。
int progress(void* output, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept {
    auto& sink = *static_cast<ResponseSink*>(output);
    if (sink.error) return 1;
    try {
        check_cancelled(sink.cancelled);
        if (ResponseSink::Clock::now() >= sink.finish_by) {
            sink.stopped_after_completion = true;
            return 1;
        }
        return 0;
    } catch (...) {
        sink.error = std::current_exception();
        return 1;
    }
}

std::size_t receive(char* data, std::size_t size, std::size_t count, void* output) noexcept {
    auto& sink = *static_cast<ResponseSink*>(output);
    if (!size || !count || sink.error) return 0;
    // Enforce the limit even without Content-Length, before multiplying or appending.
    // 即使没有 Content-Length，也要在计算字节数和追加数据前检查剩余额度。
    if (count > (sink.max_bytes - sink.received) / size) {
        if (sink.finish_by != ResponseSink::Clock::time_point::max()) {
            sink.stopped_after_completion = true;
            return 0;
        }
        sink.oversized = true;
        return 0;
    }
    const auto bytes = size * count;
    try {
        check_cancelled(sink.cancelled);
        if (!sink.received) sink.read_headers();
        sink.received += bytes;
        if (!sink.response.event_stream) {
            sink.response.body.append(data, bytes);
        } else if (sink.finish_by == ResponseSink::Clock::time_point::max() &&
                   sink.on_stream({data, bytes})) {
            // Let HTTP finish normally for connection reuse, but bound post-completion heartbeats.
            // 给 HTTP 正常结束并复用连接的机会，避免完成事件后因持续心跳而一直等待。
            sink.finish_by = ResponseSink::Clock::now() + std::chrono::milliseconds(500);
        }
        return bytes;
    } catch (...) {
        // Rethrow only after returning from libcurl's C callbacks.
        // 等 libcurl 的 C 回调返回后再抛出异常。
        sink.error = std::current_exception();
        return 0;
    }
}

#if LIBCURL_VERSION_NUM >= 0x075000
int prereq_check(void* output, char* conn_primary_ip, char*, int, int) noexcept {
    auto& sink = *static_cast<ResponseSink*>(output);
    if (sink.verify_public_peer_ip && (!conn_primary_ip || is_blocked_ip_literal(conn_primary_ip))) {
        sink.blocked_peer_ip = true;
        return CURL_PREREQFUNC_ABORT;
    }
    // libcurl can populate PRETRANSFER_TIME even when a TLS handshake times out.
    // 即使 TLS 握手超时，libcurl 也可能填入 PRETRANSFER_TIME。
    sink.connected = true;
    return CURL_PREREQFUNC_OK;
}
#endif

} // namespace（匿名命名空间）

bool is_blocked_ip_literal(std::string_view raw_ip) noexcept {
    if (raw_ip.empty()) return true;
    auto inner = raw_ip;
    if (inner.size() >= 2 && inner.front() == '[' && inner.back() == ']')
        inner = inner.substr(1, inner.size() - 2);
    if (inner.empty()) return true;
    std::array<unsigned int, 4> ip{};
    if (parse_ipv4(inner, ip)) {
        return ip[0] == 0 || ip[0] == 10 ||
               (ip[0] == 100 && ip[1] >= 64 && ip[1] <= 127) ||
               ip[0] == 127 ||
               (ip[0] == 169 && ip[1] == 254) ||
               (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) ||
               (ip[0] == 192 && ip[1] == 168) ||
               ip[0] >= 224;
    }
    if (inner.find(':') == inner.npos) return true;
    // Block IPv4-mapped IPv6 literals and non-public transition ranges (NAT64, 6to4, Teredo).
    // 拦截 IPv4 映射的 IPv6 字面量及非公网过渡地址段（NAT64、6to4、Teredo）。
    if (inner.find('.') != inner.npos) return true;
    std::array<std::uint16_t, 8> g{};
    if (!parse_ipv6_groups(inner, g)) return true;
    const bool all_zero = std::ranges::all_of(g, [](std::uint16_t v) { return v == 0; });
    const bool loopback = std::all_of(g.begin(), g.begin() + 7, [](std::uint16_t v) { return v == 0; }) &&
                          g[7] == 1;
    const bool mapped = std::all_of(g.begin(), g.begin() + 5, [](std::uint16_t v) { return v == 0; }) &&
                        g[5] == 0xffffu;
    const bool nat64 = g[0] == 0x0064u && g[1] == 0xff9bu && g[2] == 0 && g[3] == 0 && g[4] == 0 && g[5] == 0;
    const bool six_to_four = g[0] == 0x2002u;
    const bool teredo = g[0] == 0x2001u && g[1] == 0x0000u;
    return all_zero || loopback || mapped || nat64 || six_to_four || teredo ||
           (g[0] & 0xfe00u) == 0xfc00u ||
           (g[0] & 0xffc0u) == 0xfe80u ||
           (g[0] & 0xff00u) == 0xff00u;
}

bool is_blocked_private_host(std::string_view raw_host) noexcept {
    auto host = to_lower_ascii(raw_host);
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty()) return true;
    if (host == "localhost" || host.ends_with(".localhost") ||
        host.ends_with(".local") || host.ends_with(".internal")) return true;
    if (looks_like_numeric_ipv4(host) || (host.front() == '[' && host.back() == ']'))
        return is_blocked_ip_literal(host);
    return false;
}

HttpResponse perform(CURL* curl, const Endpoint& target, const std::function<bool()>& cancelled,
                     TransferOptions limits, curl_slist* headers,
                     const std::function<std::string()>& make_body,
                     const HttpClient::StreamReceiver& on_stream,
                     std::string* redirect_location) {
    std::string body;
    HttpResponse response;
    ResponseSink sink{curl, response, on_stream, cancelled, limits.max_bytes,
                      redirect_location, limits.verify_public_peer_ip};
    // Clear all borrowed pointers on every exit, retaining the connection pool.
    // 函数退出时清除所有借用的指针，同时保留连接池。
    std::unique_ptr<CURL, decltype(&curl_easy_reset)> reset(curl, curl_easy_reset);
    auto set = [curl](CURLoption option, auto value) {
        if (curl_easy_setopt(curl, option, value) != CURLE_OK)
            throw std::runtime_error("Cannot configure HTTP request");
    };
    set(CURLOPT_CURLU, target.url.get());
    // Loopback requests must stay on this machine even if a proxy is configured.
    // 即使配置了代理，回环请求也必须留在本机。
    if (target.local) set(CURLOPT_PROXY, "");
    else if (!target.proxy.empty()) {
        set(CURLOPT_PROXY, target.proxy.c_str());
        set(CURLOPT_HEADEROPT, static_cast<long>(CURLHEADER_SEPARATE));
    }
    set(CURLOPT_FOLLOWLOCATION, 0L);
    set(CURLOPT_SSL_VERIFYPEER, 1L);
    set(CURLOPT_SSL_VERIFYHOST, 2L);
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_CONNECTTIMEOUT, limits.connect);
    set(CURLOPT_TIMEOUT, limits.total);
    set(CURLOPT_TCP_KEEPALIVE, 1L);
    set(CURLOPT_TCP_KEEPIDLE, 30L);
    set(CURLOPT_TCP_KEEPINTVL, 15L);
    if (limits.low_speed_limit > 0 && limits.low_speed_time > 0) {
        set(CURLOPT_LOW_SPEED_LIMIT, limits.low_speed_limit);
        set(CURLOPT_LOW_SPEED_TIME, limits.low_speed_time);
    }
    set(CURLOPT_HEADERFUNCTION, &receive_header);
    set(CURLOPT_HEADERDATA, &sink);
    set(CURLOPT_WRITEFUNCTION, &receive);
    set(CURLOPT_WRITEDATA, &sink);
#if LIBCURL_VERSION_NUM >= 0x075000
    set(CURLOPT_PREREQFUNCTION, &prereq_check);
    set(CURLOPT_PREREQDATA, &sink);
#endif
    if (cancelled || sink.on_stream) {
        set(CURLOPT_XFERINFOFUNCTION, &progress);
        set(CURLOPT_XFERINFODATA, &sink);
        set(CURLOPT_NOPROGRESS, 0L);
    }
    if (headers) set(CURLOPT_HTTPHEADER, headers);
    if (limits.method != Method::Head) {
        set(CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(limits.max_bytes));
        // Negotiate compression for non-probe requests. The sink still bounds decoded bytes.
        // 非探测请求协商压缩传输，接收端仍会限制解压后的字节数。
        set(CURLOPT_ACCEPT_ENCODING, "");
    }
    // The body factory may reserve a budget. Check cancellation again before invoking it.
    // 请求体工厂可能预留预算，调用前再次检查取消状态。
    check_cancelled(cancelled);
    if (limits.method == Method::Post) {
        if (!make_body) throw std::invalid_argument("Expected an HTTP request body.");
        body = make_body();
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
        set(CURLOPT_POSTFIELDS, body.data());
    } else if (limits.method == Method::Head) set(CURLOPT_NOBODY, 1L);
    else set(CURLOPT_HTTPGET, 1L);
    const auto result = curl_easy_perform(curl);
    if (sink.error) std::rethrow_exception(sink.error);
    if (sink.blocked_peer_ip)
        throw std::runtime_error("Blocked private or local address resolved for web_fetch URL.");
    check_cancelled(cancelled);
    if ((result == CURLE_ABORTED_BY_CALLBACK || result == CURLE_WRITE_ERROR) && sink.stopped_after_completion)
        return response;
    if (sink.oversized || result == CURLE_FILESIZE_EXCEEDED) {
        if (limits.max_bytes >= 1024 * 1024) {
            throw std::runtime_error(std::string(limits.response_name) + " exceeds " +
                                     std::to_string(limits.max_bytes / (1024 * 1024)) + " MiB");
        }
        throw std::runtime_error(std::string(limits.response_name) + " exceeds " +
                                 std::to_string((limits.max_bytes + 1023) / 1024) + " KiB");
    }
    if (result != CURLE_OK) throw HttpConnectionError(failure(curl, result, limits, sink.connected));
    if (!sink.received) sink.read_headers();
    return response;
}

} // namespace mint::http（命名空间结束）
