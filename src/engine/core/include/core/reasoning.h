#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace mint {

// Default leaves the effort unset. Off is an explicit request to disable reasoning.
// Default 不发送强度参数。Off 显式请求停用推理。
enum class ReasoningEffort { Default, Off, Minimal, Low, Medium, High, XHigh, Max };

inline constexpr std::array<std::pair<ReasoningEffort, std::string_view>, 8> reasoning_levels{{
    {ReasoningEffort::Default, "default"}, {ReasoningEffort::Off, "off"},
    {ReasoningEffort::Minimal, "minimal"}, {ReasoningEffort::Low, "low"},
    {ReasoningEffort::Medium, "medium"}, {ReasoningEffort::High, "high"},
    {ReasoningEffort::XHigh, "xhigh"}, {ReasoningEffort::Max, "max"},
}};

inline constexpr std::optional<ReasoningEffort> parse_reasoning_effort(std::string_view text) noexcept {
    for (const auto& [level, name] : reasoning_levels)
        if (name == text) return level;
    return std::nullopt;
}

inline constexpr std::string_view reasoning_effort_name(ReasoningEffort effort) noexcept {
    for (const auto& [level, name] : reasoning_levels)
        if (effort == level) return name;
    return "default";
}

enum class ReasoningControl { Standard, Adaptive, ThinkingLevel };

struct ReasoningProfile {
    // Unknown routes expose manual overrides, but do not prompt during model selection.
    // 未知路由允许手动指定强度，选择模型时不自动弹出菜单。
    bool known = false;
    std::vector<ReasoningEffort> levels{};
    std::optional<ReasoningEffort> recommended{};
    ReasoningControl control = ReasoningControl::Standard;

    bool allows(ReasoningEffort effort) const noexcept {
        return effort == ReasoningEffort::Default || std::ranges::find(levels, effort) != levels.end();
    }
};

} // namespace mint（命名空间结束）
