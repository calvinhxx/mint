#pragma once

#include "core/glob.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mint::workspace_detail {

using mint::CompiledGlob;
using mint::compile_glob;

class GitIgnore {
public:
    bool empty() const noexcept { return rules_.empty(); }
    bool ignored(std::string_view rel_path, std::string_view name, bool is_dir) const;
    bool apply(std::string_view rel_path, std::string_view name, bool is_dir, bool current) const;

private:
    struct Rule {
        CompiledGlob glob;
        std::string prefix;
        bool anchored = false;
        bool dir_only = false;
        bool negated = false;
    };
    friend GitIgnore load_gitignore(const std::filesystem::path& directory, std::string_view rel_prefix);
    std::vector<Rule> rules_;
};

GitIgnore load_gitignore(const std::filesystem::path& directory, std::string_view rel_prefix = {});

} // namespace mint::workspace_detail（命名空间结束）
