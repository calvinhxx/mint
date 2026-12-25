#pragma once

#include "inference/budget.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mint {

// Report active routes in slot order without disclosing endpoint addresses or credentials.
// 按槽位顺序报告当前路由，不暴露端点地址或凭据。
struct ModelRouteInfo {
    std::string model;
    std::string protocol;
    Price price;
    std::string price_source;
    bool same_endpoint = false;
};

struct ContextReport {
    std::size_t bytes = 0;
    std::size_t removed = 0;
    std::size_t shortened = 0;
    std::size_t omitted = 0;
    bool unavailable = false;
    std::size_t project_bytes = 0;
    std::size_t project_wire_bytes = 0;
    std::size_t replayed = 0;
    std::vector<std::string> project_sources{};
    std::size_t summary_entries = 0;
    std::size_t summary_included = 0;
    std::size_t summary_wire_bytes = 0;
    bool semantic_included = false;
    bool semantic_omitted = false;
    // First main request excludes transient tool replay. The final request can include it.
    // 首次主请求不含本轮临时工具回放，末次请求可能包含这些内容。
    std::size_t initial_bytes = 0;
    std::size_t initial_removed = 0;
    std::optional<std::uint64_t> initial_input{};
    std::optional<std::uint64_t> final_input{};
    std::optional<std::uint64_t> final_output{};
    std::uint64_t occupancy = 0;
    std::size_t archived = 0;
    std::size_t calibrated_requests = 0;
    std::uint64_t last_input_estimate = 0;
};

enum class SummaryStatus { None, Updated, SkippedLimit, SkippedBudget, SkippedStorage, Failed, Invalid, Cancelled };

struct TurnUsage {
    TurnBudget budget;
    ContextReport context;
    std::string model;
    std::array<std::string, 2> children{};
    SummaryStatus summary_status = SummaryStatus::None;
    std::optional<std::size_t> step_limit{};
};

} // namespace mint（命名空间结束）
