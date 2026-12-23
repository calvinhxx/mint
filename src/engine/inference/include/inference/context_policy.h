#pragma once

#include "core/message.h"

#include <cstdint>
#include <span>

namespace mint {

struct ModelWindow {
    std::uint64_t context = 0;
    std::uint64_t input = 0;
    std::uint64_t output = 0;
};

struct ContextPolicy {
    std::uint64_t window;
    std::uint64_t capacity;
    std::uint64_t trigger;
    std::uint64_t target;
    std::uint64_t reserve;
    bool fallback;
};

ContextPolicy context_policy(ModelWindow window, std::uint64_t output_limit);
// This text heuristic selects context only. Request reservations use separate conservative estimates.
// 此文本估算仅用于选择上下文。请求预留使用独立的保守估算。
std::uint64_t estimate_tokens(std::size_t bytes);
std::uint64_t history_tokens(std::span<const Message> messages);
std::size_t archive_count(std::span<const Message> history, ContextPolicy policy,
                          std::uint64_t occupancy, bool previously_compacted);

} // namespace mint（命名空间结束）
