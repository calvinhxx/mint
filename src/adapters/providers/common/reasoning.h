#pragma once

#include "inference/provider.h"

#include <optional>
#include <string_view>

namespace mint {

// Both OpenAI protocols use "none" for an explicit opt-out. Omission keeps the model default.
// 两种 OpenAI 协议均使用 "none" 显式关闭推理，省略字段则保留模型默认设置。
inline std::optional<std::string_view> openai_reasoning_effort(const Turn& turn) noexcept {
    if (turn.summarizing || turn.reasoning_effort == ReasoningEffort::Default) return {};
    if (turn.reasoning_effort == ReasoningEffort::Off) return "none";
    return reasoning_effort_name(turn.reasoning_effort);
}

inline bool request_thinking_summary(const Turn& turn, const ModelProfile& profile) noexcept {
    const auto& caps = profile.reasoning_profile;
    return turn.thinking_delta && turn.reasoning_effort != ReasoningEffort::Off &&
           (!caps.known || !caps.levels.empty());
}

} // namespace mint（命名空间结束）
