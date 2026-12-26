#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct HttpConnectionError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct QueryParameter {
    std::string_view name;
    std::string_view value;
};

struct HttpResponse {
    long status = 0;
    std::string body;
    bool event_stream = false;
    std::optional<long> retry_after_seconds;
    std::optional<long> retry_after_ms;
    std::string content_type;
    std::string mcp_session_id;
    std::string request_id;
};

class HttpClient {
public:
    // Return true once the application has received a complete response.
    // 应用层收到完整响应时返回 true。
    using StreamReceiver = std::function<bool(std::string_view)>;

    HttpClient();
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;
    static void validate_base_url(const std::string& base_url, bool local_only = false);
    // Local checks only unless an unauthenticated HEAD probe is explicitly requested.
    // 默认仅执行本地检查，只有明确请求时才发送不带身份凭据的 HEAD 探测。
    static std::string diagnose(const std::string& base_url, bool network,
                                const std::function<bool()>& cancelled = {});
    // Isolate anonymous downloads from authenticated requests and connection state.
    // 匿名下载与带认证的请求及其连接状态隔离。
    static HttpResponse get_public_json(const std::string& base_url, const std::string& path,
                                        const std::function<bool()>& cancelled = {});
    // Apply the same URL policy before approval without opening a connection.
    // 授权前按相同规则校验网址，不建立连接。
    static void validate_public_url(const std::string& full_url, bool allow_loopback = false);
    // Fetch a public text/HTML/JSON resource while blocking private and link-local hosts.
    // 获取公开的文本/HTML/JSON 资源，默认拦截私网与链路本地地址。
    static HttpResponse fetch_public_text(const std::string& full_url,
                                          std::size_t max_bytes = 1024 * 1024,
                                          const std::function<bool()>& cancelled = {},
                                          bool allow_loopback = false);
    HttpResponse post_mcp(const std::string& full_url,
                          const std::vector<std::string>& extra_headers,
                          const std::string& body,
                          std::chrono::milliseconds timeout,
                          const std::function<bool()>& cancelled = {});
    HttpResponse get_json(const std::string& base_url, const std::string& path,
                          const std::vector<std::string>& extra_headers,
                          QueryParameter query = {},
                          const std::function<bool()>& cancelled = {});
    // Streamed bytes are valid only during the callback. Other responses use body.
    // 流式字节仅在回调期间有效。其他响应保存在 body 中。
    HttpResponse post_json(const std::string& base_url, const std::string& path,
                           const std::vector<std::string>& extra_headers,
                           const std::function<std::string()>& make_body,
                           const StreamReceiver& on_stream = {},
                           const std::function<bool()>& cancelled = {}, QueryParameter query = {});

private:
    struct Handle;
    std::unique_ptr<Handle> handle_;
};

} // namespace mint（命名空间结束）
