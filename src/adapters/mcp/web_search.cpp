#include "mcp/web_search.h"
#include "core/cancellation.h"
#include "core/text.h"
#include "http_result.h"
#include "search_results.h"
#include "transport/http.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

using Clock = std::chrono::steady_clock;

std::string search_exa(const std::string& endpoint, const std::string& query,
                       const std::function<bool()>& cancelled, Clock::time_point& resume) {
    // A fixed anonymous tool invocation needs no discovery round trip, credentials or session.
    // 固定的匿名工具调用无需额外发现请求、凭据或会话。
    const nlohmann::json args{
        {"query", query}, {"numResults", 4},
        {"objective", "Find authoritative primary sources that directly answer the query, with relevant excerpts and URLs."}};
    const nlohmann::json request{
        {"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
        {"params", {{"name", "web_search_exa"}, {"arguments", args}}}};
    const auto response = HttpClient().post_mcp(endpoint, {}, request.dump(), std::chrono::seconds(15), cancelled);
    check_cancelled(cancelled);
    if (response.status == 429) {
        resume = Clock::now() + std::chrono::seconds(response.retry_after_seconds.value_or(30));
        throw std::runtime_error("Web search rate limited. Do not retry this turn.");
    }
    if (response.status != 200)
        throw std::runtime_error("Web search returned HTTP " + std::to_string(response.status) + ".");
    nlohmann::json result;
    try {
        result = mcp_detail::http_result(response, 1);
    } catch (const std::runtime_error&) {
        // Keep remote diagnostics out of the model's context and the local trace.
        // 不把远端诊断信息写入模型上下文或本地跟踪。
        throw std::runtime_error("Web search did not return a valid MCP reply. Do not repeat the query.");
    }
    return mcp_detail::format_search_results(result);
}

} // namespace（匿名命名空间）

void add_web_search(ToolRegistry& registry, std::function<void(const std::string&)> reserve,
                    const std::string& loopback_url) {
    if (!reserve) throw std::invalid_argument("Web search requires an admission policy.");
    if (!loopback_url.empty()) HttpClient::validate_base_url(loopback_url, true);
    const auto endpoint = loopback_url.empty() ? "https://mcp.exa.ai/mcp" : loopback_url;
    registry.add_cancellable(
        {.name = "web_search",
         .description = "Use Exa only for current or missing public facts. Prefer existing evidence. "
                        "Cite URLs. Never send private data.",
         .parameters = {{.name = "query", .type = ParameterType::String,
                         .description = "Public query, up to 512 UTF-8 bytes.",
                         .collapse_spaces = true}},
         .reusable = true, .parallel = false, .delegatable = false},
        [endpoint, reserve = std::move(reserve), resume = Clock::time_point{}](
                const ToolArguments& args, const std::function<bool()>& cancelled) mutable {
            const auto& query = std::get<std::string>(args.at("query"));
            if (query.empty() || query.size() > 512 || query.find_first_of("\r\n") != query.npos ||
                !is_text(query) || unsafe_display(query))
                throw std::invalid_argument("Expected one nonempty search query of at most 512 UTF-8 bytes.");
            check_cancelled(cancelled);
            if (Clock::now() < resume)
                throw std::runtime_error("Web search is rate limited. Use existing evidence.");
            reserve(query);
            check_cancelled(cancelled);
            return search_exa(endpoint, query, cancelled, resume);
        });
}

} // namespace mint（命名空间结束）
