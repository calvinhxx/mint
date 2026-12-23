#pragma once

#include "inference/budget.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>

namespace mint {

// One request, including every cumulative usage snapshot from a stream.
// 每个请求独立记录用量，包括流式响应的各次累计计数。
class GeminiUsage {
public:
    void observe(const nlohmann::json& response);
    void finish(TurnBudget& budget, bool complete, bool has_output) const;

private:
    std::uint64_t prompt_ = 0;
    std::uint64_t cached_ = 0;
    std::uint64_t tools_ = 0;
    std::uint64_t candidates_ = 0;
    std::uint64_t thoughts_ = 0;
    std::uint64_t total_ = 0;
    bool valid_ = true;
    bool final_counts_ = false;
    bool cache_reported_ = false;
};

} // namespace mint（命名空间结束）
