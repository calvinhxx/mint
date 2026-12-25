#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace mint {

// Declarative agent profile discovered from project or user agent directories.
// 从项目或用户代理目录发现的声明式代理配置。
struct AgentProfile {
    std::string name;
    std::string source;
    std::string description;
    std::string instructions;
    std::vector<std::string> tools;
    std::optional<std::size_t> max_steps;
    std::size_t bytes = 0;
};

// Structured decision parsed from a lifecycle hook's stdout and exit status.
// 从生命周期钩子标准输出和退出码解析出的结构化决策。
struct HookDecision {
    bool block = false;
    std::string reason{};
    std::string system_message{};
};

} // namespace mint（命名空间结束）
