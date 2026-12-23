#include "models_dev_pricing.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>

namespace mint {
namespace {
using Json = nlohmann::json;
constexpr auto maximum_rate = Price::maximum_rate;

// Compare in the original units so binary rounding cannot turn an exact mill into two.
// 用原始单位比较，避免二进制舍入使恰好整毫美元的费率多算一个单位。
std::uint64_t nanos(double usd_per_million) {
    const auto whole = static_cast<std::uint64_t>(usd_per_million * 1000);
    return whole + (usd_per_million > static_cast<double>(whole) / 1000);
}

std::optional<Price> rates(const Json& cost) {
    if (!cost.is_object()) return {};
    const auto field = [&](const char* name) -> std::optional<double> {
        const auto it = cost.find(name);
        if (it == cost.end() || !it->is_number()) return {};
        const auto value = it->get<double>();
        if (!(value >= 0 && value <= maximum_rate / 1000)) return {};
        return value;
    };
    const auto input = field("input");
    const auto output = field("output");
    const auto read = cost.contains("cache_read") ? field("cache_read") : input;
    const auto write = cost.contains("cache_write") ? field("cache_write") : input;
    if (!input || !output || !read || !write || *input == 0 || *output == 0 || *write == 0 || *read > *input)
        return {};
    return Price{nanos(*input), nanos(*read), nanos(*output), cost.contains("cache_write") ? nanos(*write) : 0};
}

std::uint64_t round_up_ratio(std::uint64_t upper, std::uint64_t base) {
    return (upper + base - 1) / base;
}
} // namespace（匿名命名空间）

std::optional<Price> models_dev_price(const Json& cost) {
    auto price = rates(cost);
    if (!price) return {};
    for (auto it = cost.begin(); it != cost.end(); ++it)
        if (it.key().starts_with("context_over_") && it.key() != "context_over_200k") return {};

    // The legacy 200k field can duplicate an explicit tier with a different threshold.
    // 旧版 200k 字段可能重复表示一个阈值不同的显式阶梯。
    const Json* higher = nullptr;
    if (const auto tiers = cost.find("tiers"); tiers != cost.end()) {
        if (!tiers->is_array() || tiers->size() != 1) return {};
        higher = &tiers->front();
        const auto tier = higher->find("tier");
        if (tier == higher->end() || !tier->contains("type") || tier->at("type") != "context") return {};
        const auto size = tier->find("size");
        if (size == tier->end() || !size->is_number_integer()) return {};
        price->long_threshold = size->get<std::uint64_t>();
        if (!price->long_threshold || price->long_threshold > 1'000'000'000) return {};
    } else if (const auto legacy = cost.find("context_over_200k"); legacy != cost.end()) {
        higher = &*legacy;
        price->long_threshold = 200'000;
    } else {
        return price;
    }

    const auto high = rates(*higher);
    if (!high || higher->contains("tiers") || (!price->cached && high->cached)) return {};
    // Mint's one input multiplier must also cover cache reads and writes.
    // Mint 只有一个输入倍率，必须同时覆盖缓存读写费用。
    const auto write = price->write ? price->write : price->input;
    const auto high_write = high->write ? high->write : high->input;
    price->long_input_multiplier = std::max({
        round_up_ratio(high->input, price->input), round_up_ratio(high_write, write),
        price->cached ? round_up_ratio(high->cached, price->cached) : 0});
    price->long_output_percent = std::max<std::uint64_t>(100, round_up_ratio(high->output * 100, price->output));
    if (!price->valid()) return {};
    return price;
}

} // namespace mint（命名空间结束）
