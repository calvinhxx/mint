#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct ProjectRule {
    std::string path;
    std::string text;
};

using ProjectRules = std::vector<ProjectRule>;
// Return the root-to-leaf chain. Only file creation may use a missing leaf.
// 按从根到叶的顺序返回规则链，仅创建文件时允许目标文件不存在。
using ProjectResolver = std::function<ProjectRules(std::string_view, bool)>;
inline constexpr std::size_t max_project_context_bytes = 32 * 1024;

} // namespace mint（命名空间结束）
