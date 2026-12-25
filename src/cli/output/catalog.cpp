#include "catalog.h"
#include "cli/display.h"
#include "inference/model_catalog.h"
#include "inference/usage.h"

#include <algorithm>
#include <tuple>

namespace mint {
namespace {

std::string format_rates(const Price& price) {
    const auto rate = [](std::uint64_t value) {
        return std::to_string(value / 1000) + "." + std::to_string(1000 + value % 1000).substr(1);
    };
    auto text = rate(price.input) + "," + rate(price.cached) + "," + rate(price.output) + "," +
                rate(price.write ? price.write : price.input);
    if (price.long_threshold) text += "  long context above " + std::to_string(price.long_threshold);
    if (price.free()) text += "  local, no credentials";
    return text;
}

} // namespace（匿名命名空间）

std::string format_models(std::span<const ModelRouteInfo> routes) {
    std::string text = "USD per million tokens (input,cached,output,write)\n";
    const bool pair = routes.size() == 3;
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const auto& route = routes[i];
        if (!i) text += pair ? "Main        " : "Main      ";
        else if (!pair) text += "Subagent  ";
        else text += i == 1 ? "Subagent 1  " : "Subagent 2  ";
        text += route.model + " (" + route.protocol + ")  " + format_rates(route.price);
        if (!route.price_source.empty()) text += "  " + route.price_source;
        if (i) text += route.same_endpoint ? "  same endpoint" : "  separate endpoint";
        text += '\n';
    }
    if (routes.size() == 1) text += "Subagent  disabled (use --delegate)\n";
    if (pair) text += "Parallel delegation enabled\n";
    return text;
}

ModelSections::ModelSections(const ModelCatalog& catalog) {
    for (const auto& item : catalog.entries) {
        if (!item.capabilities.incompatibility().empty()) incompatible.push_back(&item);
        else if (!item.price) missing.push_back(&item);
        else selectable.push_back(&item);
    }
    // Group other APIs by use without changing the picker order.
    // 按用途归类其他接口，不改变选择器的编号顺序。
    std::sort(incompatible.begin(), incompatible.end(), [](const auto* a, const auto* b) {
        return std::tie(a->capabilities.other_api, a->id) < std::tie(b->capabilities.other_api, b->id);
    });
}

std::string ModelSections::summary(const ModelCatalog& catalog) const {
    return catalog.provider + " · " + std::to_string(catalog.entries.size()) +
           (catalog.local_only ? " local suggestions · " : " discovered · ") +
           std::to_string(selectable.size()) + " selectable · " + std::to_string(missing.size()) +
           (missing.size() == 1 ? " missing rate · " : " missing rates · ") +
           std::to_string(incompatible.size()) + " incompatible\n";
}

std::string describe_entry(const CatalogEntry& entry, bool compact) {
    const auto& caps = entry.capabilities;
    if (!caps.other_api.empty()) return entry.id + "  " + std::string(caps.other_api);
    if (caps.tools == ToolSupport::Unsupported) return entry.id + "  tools unsupported";
    if (const auto reason = caps.incompatibility(); !reason.empty()) return entry.id + "  " + std::string(reason);
    std::string text = entry.id + "  " + (entry.price ? format_rates(*entry.price) : "price unknown");
    if (!entry.price_origin.empty()) text += "  " + entry.price_origin;
    if (compact) {
        if (caps.tools == ToolSupport::Unknown) text += "  tools unknown";
        return text;
    }
    text += caps.tools == ToolSupport::Supported ? "  tools supported" : "  tools unknown";
    if (caps.reasoning.value_or(false)) {
        text += "  reasoning";
        if (caps.effort_options) {
            for (const auto level : caps.effort_options->levels)
                text += " " + std::string(reasoning_effort_name(level));
        }
    }
    if (caps.image_input.value_or(false)) text += "  vision";
    if (caps.context_tokens) text += "  context " + std::to_string(*caps.context_tokens);
    if (caps.max_input_tokens) text += "  max input " + std::to_string(*caps.max_input_tokens);
    if (caps.max_output_tokens) text += "  max output " + std::to_string(*caps.max_output_tokens);
    return text;
}

std::string format_catalog(const ModelCatalog& catalog) {
    const ModelSections sections(catalog);
    std::string text = sections.summary(catalog);
    if (!catalog.metadata_status.empty()) text += catalog.metadata_status + "\n";
    text += rate_legend;
    if (catalog.fixed_price) text += fixed_price_notice;
    const auto section = [&](const char* title, const ModelSections::Entries& entries) {
        if (entries.empty()) return;
        text += std::string("\n") + title + " (" + std::to_string(entries.size()) + ")\n";
        for (const auto* item : entries) text += "  " + describe_entry(*item) + "\n";
    };
    section("Selectable", sections.selectable);
    section("Missing rates", sections.missing);
    if (!sections.missing.empty())
        text += "Set MINT_PRICE_PER_MTOK before using a model with an unknown price.\n";
    section("Incompatible with this agent", sections.incompatible);
    return text;
}

} // namespace mint（命名空间结束）
