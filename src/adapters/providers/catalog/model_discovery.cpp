#include "model_discovery.h"
#include "common/api_auth.h"
#include "common/model_id.h"
#include "core/cancellation.h"
#include "core/text.h"
#include "model_capabilities.h"
#include "transport/http.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>
#include <stdexcept>

namespace mint {
namespace {
using Json = nlohmann::json;
constexpr std::size_t max_pages = 16;
constexpr std::size_t max_models = 2048;

Json parse_page(const HttpResponse& reply, const std::string& key_variable, const char* collection) {
    if (reply.status == 401 || reply.status == 403)
        throw std::runtime_error("Model list access denied (HTTP " + std::to_string(reply.status) +
                                 "). Check " + key_variable + " and model list permissions.");
    if (reply.status != 200)
        throw std::runtime_error("Model list request failed (HTTP " + std::to_string(reply.status) + ").");
    // Never include raw provider responses or parser diagnostics in terminal output.
    // 终端输出不得包含服务商响应原文或解析器诊断信息。
    const auto bounded = [](int depth, Json::parse_event_t, Json&) {
        if (depth > 32) throw std::runtime_error("Model list response is too deeply nested.");
        return true;
    };
    auto page = Json::parse(reply.body, bounded, false);
    if (!page.is_object() || !page.contains(collection) || !page.at(collection).is_array())
        throw std::runtime_error(std::string("Invalid model list response. Expected a ") + collection + " array.");
    return page;
}

std::string next_cursor(const Json& page, bool gemini) {
    const auto id = page.find(gemini ? "nextPageToken" : "last_id");
    if (gemini) {
        if (id == page.end() || *id == "") return {};
    } else {
        const auto more = page.find("has_more");
        if (more == page.end() || more->is_null() || *more == false) return {};
        if (!more->is_boolean()) throw std::runtime_error("Invalid model list pagination.");
    }
    if (id == page.end() || !id->is_string()) throw std::runtime_error("Invalid model list pagination.");
    const auto& cursor = id->get_ref<const std::string&>();
    if (cursor.empty() || cursor.size() > 1024 || !is_text(cursor) || cursor.find_first_of("\r\n") != cursor.npos)
        throw std::runtime_error("Invalid model list cursor.");
    return cursor;
}

std::string model_id(const Json& item, bool gemini) {
    const auto field = item.find(gemini ? "name" : "id");
    if (field == item.end() || !field->is_string()) return {};
    std::string_view id = field->get_ref<const std::string&>();
    if (gemini) {
        // Only publish callable model IDs, never a resource path supplied by the listing.
        // 仅展示可调用的模型标识，不直接使用目录返回的资源路径。
        constexpr std::string_view prefix = "models/";
        const auto methods = item.find("supportedGenerationMethods");
        if (!id.starts_with(prefix) || methods == item.end() || !methods->is_array() ||
            std::find(methods->begin(), methods->end(), "generateContent") == methods->end()) return {};
        id.remove_prefix(prefix.size());
        if (!valid_gemini_id(id)) return {};
    } else if (!valid_model_id(id)) return {};
    return std::string(id);
}
} // namespace（匿名命名空间）

std::vector<CatalogEntry> fetch_models(Api api, const std::string& base, const KeySource& key_variable,
                                       bool anonymous, const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    HttpClient::validate_base_url(base, anonymous);
    const auto key = anonymous ? "" : api_key(key_variable);
    const auto headers = api_headers(api, key);
    const auto* path = api_models_path(api);
    const bool gemini = api == Api::Gemini;
    const auto* collection = gemini ? "models" : "data";
    const auto* parameter = gemini ? "pageToken" : "after_id";
    HttpClient client;
    std::vector<CatalogEntry> entries;
    std::set<std::string> seen, cursors;
    std::string cursor;
    for (std::size_t i = 0; i < max_pages; ++i) {
        const auto page = parse_page(client.get_json(base, path, headers, {parameter, cursor}, cancelled),
                                     key_variable.variable, collection);
        for (const auto& item : page.at(collection)) {
            check_cancelled(cancelled);
            const auto id = model_id(item, gemini);
            if (id.empty() || id == key || !seen.insert(id).second) continue;
            if (entries.size() == max_models) throw std::runtime_error("Model list exceeds 2048 entries.");
            entries.push_back({id, model_capabilities(api, base, id, &item), std::nullopt});
        }
        cursor = next_cursor(page, gemini);
        if (cursor.empty()) return entries;
        if (!cursors.insert(cursor).second || (!key.empty() && cursor == key))
            throw std::runtime_error("Invalid or repeated model list cursor.");
    }
    throw std::runtime_error("Model list exceeds 16 pages.");
}

} // namespace mint（命名空间结束）
