#include "inference/model_catalog.h"

namespace mint {

std::string CatalogEntry::price_source(bool stale) const {
    return stale && !price_origin.empty() ? price_origin + " (stale cache)" : price_origin;
}

std::string_view ModelCapabilities::incompatibility() const {
    if (!other_api.empty()) return "This model requires a different API and cannot run in this agent.";
    if (tools == ToolSupport::Unsupported) return "This model does not support agent tools.";
    if (max_output_tokens && *max_output_tokens < TurnBudget::minimum_output)
        return "This model cannot provide the minimum 16 output tokens.";
    return {};
}

} // namespace mint（命名空间结束）
