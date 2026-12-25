#include "windows_proxy.h"

#ifdef _WIN32
#include <windows.h>
#include <shlwapi.h>
#include <winhttp.h>

namespace mint::http {
namespace {

struct ProxyConfig {
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG config{};
    ~ProxyConfig() {
        GlobalFree(config.lpszProxy);
        GlobalFree(config.lpszProxyBypass);
        GlobalFree(config.lpszAutoConfigUrl);
    }
};

bool eligible(std::string_view host) {
    return host == "api.openai.com" || host == "generativelanguage.googleapis.com" ||
           host == "api.anthropic.com" || host == "models.dev";
}

bool bypass(const std::wstring& host, std::wstring_view list) {
    constexpr auto separators = L";, \t\r\n";
    while (!list.empty()) {
        const auto start = list.find_first_not_of(separators);
        if (start == list.npos) break;
        list.remove_prefix(start);
        const std::wstring pattern(list.substr(0, list.find_first_of(separators)));
        if (PathMatchSpecW(host.c_str(), pattern.c_str()) ||
            PathMatchSpecW((host + L":443").c_str(), pattern.c_str()) ||
            PathMatchSpecW((L"https://" + host).c_str(), pattern.c_str()) ||
            PathMatchSpecW((L"https://" + host + L":443").c_str(), pattern.c_str())) return true;
        list.remove_prefix(pattern.size());
    }
    return false;
}

} // namespace（匿名命名空间）

// Accept one manually configured loopback HTTP proxy. Never execute a PAC script or import proxy credentials.
// 仅接受手动配置的单一本机 HTTP 代理，不执行 PAC 脚本，也不导入代理凭据。
std::string windows_local_proxy(std::string_view host) {
    if (!eligible(host)) return {};
    ProxyConfig settings;
    auto& config = settings.config;
    if (!WinHttpGetIEProxyConfigForCurrentUser(&config) || !config.lpszProxy ||
        (config.lpszAutoConfigUrl && *config.lpszAutoConfigUrl)) return {};
    return select_windows_proxy(host, config.lpszProxy, config.lpszProxyBypass ? config.lpszProxyBypass : L"");
}

std::string select_windows_proxy(std::string_view host, std::wstring_view proxy, std::wstring_view exceptions) {
    if (!eligible(host) || bypass(std::wstring(host.begin(), host.end()), exceptions)) return {};
    const auto colon = proxy.rfind(L':');
    if (colon == proxy.npos) return {};
    const auto address = proxy.substr(0, colon);
    if (address != L"127.0.0.1" && address != L"localhost" && address != L"[::1]") return {};
    const auto digits = proxy.substr(colon + 1);
    if (digits.empty() || digits.size() > 5) return {};
    unsigned port = 0;
    for (const auto c : digits) {
        if (c < L'0' || c > L'9') return {};
        port = port * 10 + static_cast<unsigned>(c - L'0');
    }
    if (!port || port > 65535) return {};
    return (address == L"[::1]" ? "http://[::1]:" : "http://127.0.0.1:") + std::to_string(port);
}

} // namespace mint::http（命名空间结束）
#else
namespace mint::http {
std::string windows_local_proxy(std::string_view) { return {}; }
std::string select_windows_proxy(std::string_view, std::wstring_view, std::wstring_view) { return {}; }
} // namespace mint::http（命名空间结束）
#endif
