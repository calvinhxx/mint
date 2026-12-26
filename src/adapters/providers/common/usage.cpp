#include "common/usage.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <limits>

namespace mint {
using Json = nlohmann::json;

std::optional<std::uint64_t> token_count(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_unsigned()) return {};
    return it->get<std::uint64_t>();
}

std::optional<Usage> account_openai_usage(const Json& response, TurnBudget& budget, Api api,
                                         bool complete, bool has_output) {
    const auto usage = response.find("usage");
    if (usage == response.end() || !usage->is_object()) return {};
    const bool chat = api == Api::ChatCompletions;
    const auto input = token_count(*usage, chat ? "prompt_tokens" : "input_tokens");
    const auto output = token_count(*usage, chat ? "completion_tokens" : "output_tokens");
    const auto total = token_count(*usage, "total_tokens");
    bool invalid = false;
    const auto detail = [&](const char* group, const char* key) -> std::optional<std::uint64_t> {
        const auto it = usage->find(group);
        if (it == usage->end() || it->is_null()) return {};
        if (!it->is_object()) {
            invalid = true;
            return {};
        }
        const auto count = token_count(*it, key);
        if (it->contains(key) && !count) invalid = true;
        return count;
    };
    const auto* input_details = chat ? "prompt_tokens_details" : "input_tokens_details";
    const auto cached = detail(input_details, "cached_tokens");
    const auto written = chat ? std::nullopt : detail(input_details, "cache_write_tokens");
    const auto reasoning = detail(chat ? "completion_tokens_details" : "output_tokens_details", "reasoning_tokens");

    // Disjoint cache reads and writes are part of input. Reasoning is part of output.
    // 缓存读取与写入互不重叠，均包含在输入中。推理计入输出。
    const auto reads = cached.value_or(0);
    const auto writes = std::min(written.value_or(0), std::numeric_limits<std::uint64_t>::max() - reads);
    auto known_input = std::max(input.value_or(0), reads + writes);
    auto known_output = std::max(output.value_or(0), reasoning.value_or(0));

    // Derived counts can prove an overrun but cannot release a reservation.
    // 推算出的用量可以证明已经超限，但不能用于释放预留。
    if (total && !output && input && *total >= *input)
        known_output = std::max(known_output, *total - *input);
    if (total && !input && output && *total >= *output)
        known_input = std::max(known_input, *total - *output);
    if (!input || !output || invalid || *input != known_input || *output != known_output ||
        (*output == 0 && has_output) ||
        (usage->contains("total_tokens") && (!total || *total < *input || *total - *input != *output))) {
        budget.check_partial_usage(known_input, known_output, total.value_or(0));
        return {};
    }
    const Usage reported{*input, reads, *output, written};
    if (complete) budget.settle(reported, cached.has_value());
    else budget.check_partial_usage(*input, *output, total.value_or(0));
    return reported;
}

} // namespace mint（命名空间结束）
