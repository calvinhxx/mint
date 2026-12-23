#pragma once

#include "core/text.h"

#include <string_view>

namespace mint {

// Gemini places the model ID in one URL path segment.
// Gemini 的模型 ID 只占一个 URL 路径段。
inline bool valid_gemini_id(std::string_view name) {
    constexpr std::string_view allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    return !name.empty() && name.size() <= 256 && name.find_first_of("._-") != 0 &&
           name.find_first_not_of(allowed) == name.npos;
}

inline bool valid_model_id(std::string_view name) {
    return !name.empty() && name.size() <= 256 && !name.starts_with('-') &&
           name.find_first_of(" \t\r\n") == name.npos && is_text(name) && !unsafe_display(name);
}

} // namespace mint（命名空间结束）
