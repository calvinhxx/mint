#include "models_dev.h"
#include "core/cancellation.h"
#include "common/model_id.h"
#include "models_dev_pricing.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <stdexcept>

namespace mint {
namespace {
using Json = nlohmann::json;

std::optional<std::uint64_t> limit(const Json& limits, const char* key) {
    const auto it = limits.find(key);
    if (it == limits.end() || !it->is_number_unsigned()) return {};
    const auto value = it->get<std::uint64_t>();
    if (value == 0 || value > 1'000'000'000) return {};
    return value;
}

ModelCapabilities capabilities(const Json& model, bool google) {
    ModelCapabilities caps;
    const auto tools = model.find("tool_call");
    if (tools != model.end() && tools->is_boolean())
        caps.tools = tools->get<bool>() ? ToolSupport::Supported : ToolSupport::Unsupported;
    const auto reasoning = model.find("reasoning");
    if (reasoning != model.end() && reasoning->is_boolean()) caps.reasoning = reasoning->get<bool>();
    if (const auto it = model.find("limit"); it != model.end()) {
        caps.context_tokens = limit(*it, "context");
        caps.max_input_tokens = limit(*it, "input");
        caps.max_output_tokens = limit(*it, "output");
    }
    if (const auto modes = model.find("modalities"); modes != model.end()) {
        const auto input = modes->find("input");
        if (input != modes->end() && input->is_array())
            caps.image_input = std::find(input->begin(), input->end(), "image") != input->end();
        if (const auto output = modes->find("output"); google && output != modes->end() &&
            (!output->is_array() || output->size() != 1 || output->front() != "text"))
            caps.other_api = "Non-text output";
    }
    return caps;
}
} // namespace（匿名命名空间）

bool ModelsDevSnapshot::valid_download(const ModelsDevSnapshot* previous) const {
    const auto priced = [](const ModelsDevSnapshot& snapshot, std::string_view name) {
        const auto found = snapshot.providers.find(name);
        if (found == snapshot.providers.end()) return false;
        for (const auto& [id, entry] : found->second)
            if (entry.price && (name != "google" || entry.capabilities.incompatibility().empty())) return true;
        return false;
    };
    // Keep accepting two-provider downloads until a working Google catalog would be lost.
    // 继续接受双服务商下载，除非更新会丢失已有的可用 Google 目录。
    return priced(*this, "openai") && priced(*this, "anthropic") &&
           (!previous || !priced(*previous, "google") || priced(*this, "google"));
}

ModelsDevSnapshot parse_models_dev(std::string_view body, std::string* compact,
                                   const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    if (body.empty() || body.size() > 16 * 1024 * 1024) throw std::runtime_error("Invalid Models.dev size.");
    // Only keep supported providers. Ignore remote endpoints, headers, credentials and request defaults.
    // 仅保留已支持的服务商。忽略远端提供的地址、请求头、凭据及请求默认值。
    const auto filter = [&](int depth, Json::parse_event_t event, Json& value) {
        if (depth > 40) throw std::runtime_error("Invalid Models.dev nesting.");
        if (depth == 1 && event == Json::parse_event_t::key) {
            check_cancelled(cancelled);
            return value == "openai" || value == "anthropic" || value == "google";
        }
        return true;
    };
    const auto data = Json::parse(body.begin(), body.end(), filter, false);
    if (!data.is_object()) throw std::runtime_error("Invalid Models.dev document.");
    ModelsDevSnapshot result;
    Json saved;
    for (const auto* name : {"openai", "anthropic", "google"}) {
        const bool google = std::string_view(name) == "google";
        const auto source = data.find(name);
        if (source == data.end() || !source->is_object() ||
            (source->contains("id") && source->at("id") != name)) continue;
        const auto models = source->find("models");
        if (models == source->end() || !models->is_object()) continue;
        for (const auto& [id, model] : models->items()) {
            check_cancelled(cancelled);
            if (!(google ? valid_gemini_id(id) : valid_model_id(id)) || !model.is_object() ||
                (model.contains("id") && model.at("id") != id)) continue;
            if (++result.count > 4096) throw std::runtime_error("Too many Models.dev entries.");
            CatalogEntry entry{id, capabilities(model, google), std::nullopt};
            if (const auto cost = model.find("cost"); cost != model.end()) entry.price = models_dev_price(*cost);
            result.providers[name].emplace(id, std::move(entry));
            if (!compact) continue;
            auto& record = saved[name]["models"][id];
            record["id"] = id;
            for (const auto* field : {"cost", "limit", "tool_call", "reasoning", "modalities"})
                if (model.contains(field)) record[field] = model.at(field);
        }
    }
    if (!result.count) throw std::runtime_error("No supported entries in Models.dev document.");
    if (compact) *compact = saved.dump();
    return result;
}

} // namespace mint（命名空间结束）
