#include "workspace/workspace.h"
#include "files/paths.h"
#include "files/text_file.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {
namespace fs = std::filesystem;

bool regular(const fs::path& file) {
    std::error_code error;
    return fs::is_regular_file(fs::symlink_status(file, error));
}

bool directory(const fs::path& file) {
    std::error_code error;
    return fs::is_directory(fs::symlink_status(file, error));
}

bool contains_line(const fs::path& file, std::string_view expected) {
    std::error_code error;
    if (!regular(file) || fs::file_size(file, error) > 256 * 1024 || error) return false;
    try {
        const auto text = workspace_detail::load_text(file, {});
        workspace_detail::Lines lines{text};
        while (lines.next({}))
            if (lines.text == expected) return true;
    } catch (const std::runtime_error&) {}
    return false;
}

// Only substitute a single safe directory component. Never import a script from project metadata.
// 只允许插入单个安全目录名，不从项目元数据中提取待执行脚本。
bool safe_component(std::string_view name) {
    return !name.empty() && name.size() <= 96 && !name.starts_with('.') &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == name.npos;
}

} // namespace（匿名命名空间）

std::vector<VerificationCheck> Workspace::verification_checks() const {
    const auto& root = root_path();
    std::vector<VerificationCheck> checks;
    if (regular(root / "CMakeLists.txt") && directory(root / "build")) {
        const auto home = "CMAKE_HOME_DIRECTORY:INTERNAL=" + workspace_detail::utf8(root);
        const auto add_build = [&](const std::string& dir) {
            if (regular(root / dir / "CTestTestfile.cmake") &&
                contains_line(root / dir / "CMakeCache.txt", home))
                checks.push_back({dir, "cmake --build " + dir + " && ctest --test-dir " + dir +
                                      " --no-tests=error --output-on-failure"});
        };
        add_build("build");
        std::size_t count = 0;
        for (const auto& entry : fs::directory_iterator(root / "build")) {
            if (++count > 512) throw std::runtime_error("Too many build entries. Specify --verify COMMAND.");
            const auto name = workspace_detail::utf8(entry.path().filename());
            if (safe_component(name) && directory(entry.path())) add_build("build/" + name);
        }
    }
    if (regular(root / "pytest.ini") || regular(root / ".pytest.ini") ||
        contains_line(root / "setup.cfg", "[tool:pytest]") ||
        contains_line(root / "tox.ini", "[pytest]") ||
        contains_line(root / "pyproject.toml", "[tool.pytest.ini_options]") ||
        contains_line(root / "pyproject.toml", "[tool.pytest]"))
        checks.push_back({"pytest", "python3 -m pytest -q"});
    if (regular(root / "Cargo.toml")) checks.push_back({"cargo", "cargo test"});
    if (regular(root / "go.mod")) checks.push_back({"go", "go test ./..."});
    if (regular(root / "Package.swift")) checks.push_back({"swift", "swift test"});
    if (regular(root / "package.json")) {
        if (regular(root / "package-lock.json") || regular(root / "npm-shrinkwrap.json"))
            checks.push_back({"npm", "npm test"});
        if (regular(root / "pnpm-lock.yaml")) checks.push_back({"pnpm", "pnpm test"});
        if (regular(root / "yarn.lock")) checks.push_back({"yarn", "yarn test"});
        if (regular(root / "bun.lock") || regular(root / "bun.lockb")) checks.push_back({"bun", "bun run test"});
    }
    std::ranges::sort(checks, {}, &VerificationCheck::command);
    return checks;
}

std::vector<std::string> Workspace::verification_commands() const {
    std::vector<std::string> commands;
    for (auto& check : verification_checks()) commands.push_back(std::move(check.command));
    return commands;
}

} // namespace mint（命名空间结束）
