#pragma once

#include <string>

namespace mint {

struct Message {
    std::string role;
    std::string content;
};

// Compact, bounded record of a tool call kept across exchanges for session continuity.
// 跨轮保留的精简有界工具调用轨迹，用于保持多轮会话连续性。
struct ToolTrace {
    std::string name;
    std::string target;
    bool failed = false;
    std::string summary;

    bool operator==(const ToolTrace&) const = default;
};

} // namespace mint（命名空间结束）
