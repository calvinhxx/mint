#pragma once

#include "inference/usage.h"
#include "protocol/status.h"

#include <string>
#include <string_view>

namespace mint {

std::string format_usd(std::uint64_t nano_usd);
std::string format_cost(const BudgetSnapshot& usage);

inline std::string_view summary_outcome(SummaryStatus status) {
    switch (status) {
    case SummaryStatus::None: return "local excerpts only";
    case SummaryStatus::Updated: return "updated";
    case SummaryStatus::SkippedLimit: return "skipped (request limit)";
    case SummaryStatus::SkippedBudget: return "skipped (budget)";
    case SummaryStatus::SkippedStorage: return "skipped (session changed or unavailable)";
    case SummaryStatus::Failed: return "failed";
    case SummaryStatus::Invalid: return "invalid response";
    case SummaryStatus::Cancelled: return "cancelled";
    }
    return "unknown";
}

// Hint for WSL users when a connection fails because Linux builds do not read Windows loopback proxies automatically.
// Linux 版不会自动读取 Windows 本机回环代理，WSL 下连接失败时给出排查提示。
inline constexpr std::string_view wsl_proxy_hint =
    "In WSL, check HTTPS_PROXY and wslinfo --networking-mode. "
    "Windows loopback proxies need mirrored networking with autoProxy=true (or HTTPS_PROXY).\n";

} // namespace mint（命名空间结束）
