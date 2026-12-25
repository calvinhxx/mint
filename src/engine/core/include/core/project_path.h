#pragma once

#include <algorithm>
#include <iterator>
#include <string_view>

namespace mint::project_path {

// Only explicitly named project paths may use these components. Discovery still skips dot names.
// 仅显式指定的项目路径可以使用这些分量，自动发现仍跳过点开头的名称。
inline bool allowed_dot_component(std::string_view name, bool last) noexcept {
    static constexpr std::string_view directories[] = {
        ".github", ".vscode", ".devcontainer", ".circleci", ".gitlab", ".buildkite",
        ".cargo", ".husky", ".storybook", ".changeset", ".claude", ".agents", ".codex", ".well-known"
    };
    if (std::ranges::find(directories, name) != std::end(directories)) return true;
    if (!last) return false;
    static constexpr std::string_view files[] = {
        ".gitignore", ".gitattributes", ".gitmodules", ".editorconfig",
        ".clang-format", ".clang-tidy", ".dockerignore",
        ".env.example", ".env.sample", ".env.template", ".npmrc.example",
        ".prettierrc", ".prettierrc.json", ".prettierrc.yml", ".prettierrc.yaml", ".prettierignore",
        ".eslintrc", ".eslintrc.json", ".eslintrc.yml", ".eslintrc.yaml", ".eslintignore",
        ".stylelintrc", ".stylelintrc.json", ".babelrc",
        ".nvmrc", ".node-version", ".python-version", ".ruby-version", ".tool-versions",
        ".flake8", ".pylintrc", ".pre-commit-config.yaml", ".gitlab-ci.yml", ".travis.yml",
        ".mailmap", ".npmignore", ".browserslistrc",
        ".markdownlint.json", ".markdownlint.yaml", ".yamllint", ".yamllint.yml"
    };
    return std::ranges::find(files, name) != std::end(files);
}

// Saved paths and exact permission rules use slash-separated components with no aliases.
// 存档路径和精确权限规则采用斜杠分隔的路径分量，不允许别名。
inline bool valid_components(std::string_view path) noexcept {
    for (;;) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        const bool last = slash == path.npos;
        if (part.empty() || (part.front() == '.' && !allowed_dot_component(part, last))) return false;
        if (last) return true;
        path.remove_prefix(slash + 1);
    }
}

} // namespace mint::project_path（命名空间结束）
