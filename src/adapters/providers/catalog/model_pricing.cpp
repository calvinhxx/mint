#include "model_pricing.h"

#include <span>

namespace mint {

std::optional<Price> builtin_price(Api api, std::string_view model, std::string_view endpoint) {
    // A known rate applies only to the exact protocol and endpoint. It says nothing about availability.
    // 已知费率仅适用于协议和端点完全匹配的情况，不代表该模型可用。
    struct ModelRate {
        std::string_view name;
        Price price;
        std::string_view alias{};
    };
    static constexpr ModelRate responses[] = {
        // The rolling Chat alias has its own published rate, independent of the current snapshot.
        // 滚动更新的 Chat 别名有独立公布的费率，无需推断当前指向的快照。
        {"chat-latest", {5000, 500, 30000}},
        {"gpt-5.4-mini", {}, "gpt-5.4-mini-2026-03-17"},
        {"gpt-6-luna", {100, 10, 500, 125, 272000}},
        {"gpt-6.2-sol", {2000, 100, 10000, 2500, 272000}},
    };
    static constexpr ModelRate messages[] = {
        {"claude-sonnet-5-5", {2000, 100, 10000, 2500}},
        {"claude-sonnet-4-6", {3000, 300, 15000, 3750}},
        {"claude-opus-5-5", {4000, 200, 20000, 5000}},
        {"claude-haiku-5-5", {100, 10, 500, 125, 100000, 5, 500}},
    };
    // Standard text rates include thinking in output. Mint uses implicit caching only.
    // 标准文本费率将思考计入输出。Mint 仅使用隐式缓存。
    static constexpr ModelRate gemini[] = {
        {"gemini-3.1-flash-lite", {250, 25, 1500}},
        {"gemini-3.5-flash-lite", {300, 30, 2500}},
        {"gemini-3.1-pro-preview", {2000, 200, 12000, 0, 200000}},
    };
    std::span<const ModelRate> rates;
    if (api == Api::Responses && endpoint == openai_base) rates = responses;
    if (api == Api::Messages && endpoint == anthropic_base) rates = messages;
    if (api == Api::Gemini && endpoint == google_base) rates = gemini;
    for (const auto& rate : rates)
        if (rate.name == model || (!rate.alias.empty() && rate.alias == model)) return rate.price;
    return std::nullopt;
}

} // namespace mint（命名空间结束）
