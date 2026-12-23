#include "google/gemini_usage.h"
#include "common/usage.h"

#include <nlohmann/json.hpp>

#include <algorithm>

namespace mint {

void GeminiUsage::observe(const nlohmann::json& response) {
    final_counts_ = false;
    const auto usage = response.find("usageMetadata");
    if (usage == response.end() || usage->is_null()) return;
    if (!usage->is_object()) {
        valid_ = false;
        return;
    }

    // Keep the largest value per field, even if a sibling is invalid. Bound sums above both ledger limits.
    // 即使其他字段无效也保留各项最大值。截断上界高于账本的输入和输出上限之和。
    const auto update = [&](const char* key, std::uint64_t& high) {
        if (!usage->contains(key)) return false;
        const auto next = token_count(*usage, key);
        if (!next || *next < high) {
            valid_ = false;
            return false;
        }
        high = std::min(*next, 2 * TurnBudget::maximum_tokens + 1);
        return true;
    };
    const bool prompt = update("promptTokenCount", prompt_);
    cache_reported_ = update("cachedContentTokenCount", cached_);
    update("toolUsePromptTokenCount", tools_);
    update("candidatesTokenCount", candidates_);
    update("thoughtsTokenCount", thoughts_);
    const bool total = update("totalTokenCount", total_);
    if ((prompt && cached_ > prompt_) || (total && total_ < prompt_ + tools_ + candidates_ + thoughts_))
        valid_ = false;
    final_counts_ = prompt && total;
}

void GeminiUsage::finish(TurnBudget& budget, bool complete, bool has_output) const {
    // Cached tokens are a subset of the prompt. Tool prompts and hidden thoughts are separate counts.
    // 缓存命中已包含在提示词中。工具提示和隐藏思考分别计入额外输入和输出。
    const auto input = std::max(prompt_, cached_) + tools_;
    const auto output = candidates_ + thoughts_;
    if (complete && valid_ && final_counts_ && prompt_ && total_ == input + output && (output || !has_output)) {
        budget.settle({input, cache_reported_ ? cached_ : 0, output}, cache_reported_);
        return;
    }

    // An unexplained total can expose missing thought tokens, but cannot earn a discount or release a hold.
    // 合计与分项的差值可能揭示遗漏的思考 token，但不能用于抵扣费用或释放预留。
    const auto implied_output = prompt_ && total_ > input ? total_ - input : 0;
    const auto implied_input = !prompt_ && output && total_ > output ? total_ - output : 0;
    budget.check_partial_usage(std::max(input, implied_input), std::max(output, implied_output), total_);
}

} // namespace mint（命名空间结束）
