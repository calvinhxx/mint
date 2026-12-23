#pragma once

#include <array>
#include <optional>
#include <string>

namespace mint {

struct ModelChoice {
    std::optional<std::string> provider;
    std::optional<std::string> model;
};

struct ModelOptions {
    ModelChoice primary;
    std::array<ModelChoice, 2> children;
    bool delegation = false;
    bool parallel_subagents = false;
};

} // namespace mint（命名空间结束）
