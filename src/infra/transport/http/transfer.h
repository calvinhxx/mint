#pragma once

#include "transport/http.h"

#include <curl/curl.h>

#include <cstddef>
#include <memory>

namespace mint::http {

using Url = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>;

struct Endpoint {
    Url url;
    bool local;
    std::string proxy{};
};

enum class Method { Head, Get, Post };

// The caller chooses the limits. The transfer applies them to the decoded response.
// 调用方选择限制，传输层将限制应用于解码后的响应。
struct TransferOptions {
    Method method;
    long connect;
    long total;
    std::size_t max_bytes;
    const char* response_name = "API response";
    long low_speed_limit = 0;
    long low_speed_time = 0;
    bool verify_public_peer_ip = false;
};

bool is_blocked_ip_literal(std::string_view raw_ip) noexcept;
bool is_blocked_private_host(std::string_view raw_host) noexcept;

HttpResponse perform(CURL* curl, const Endpoint& target, const std::function<bool()>& cancelled,
                     TransferOptions options, curl_slist* headers = nullptr,
                     const std::function<std::string()>& make_body = {},
                     const HttpClient::StreamReceiver& on_stream = {},
                     std::string* redirect_location = nullptr);

} // namespace mint::http（命名空间结束）
