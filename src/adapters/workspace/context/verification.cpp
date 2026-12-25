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

bool has_line(const fs::path& file, const auto& matches) {
    std::error_code error;
    if (!regular(file) || fs::file_size(file, error) > 256 * 1024 || error) return false;
    try {
        const auto text = workspace_detail::load_text(file, {});
        workspace_detail::Lines lines{text};
        while (lines.next({}))
            if (matches(lines.text)) return true;
    } catch (const std::runtime_error&) {}
    return false;
}

bool contains_line(const fs::path& file, std::string_view expected) {
    return has_line(file, [&](std::string_view line) { return line == expected; });
}

// Use a known configuration only. Never interpolate arbitrary cache entries into shell commands.
// 仅选择已知配置，绝不将任意缓存条目插入命令。
std::string build_config(const fs::path& cache) {
    std::string config;
    has_line(cache, [&](std::string_view line) {
        constexpr std::string_view key = "CMAKE_CONFIGURATION_TYPES:STRING=";
        if (!line.starts_with(key)) return false;
        const auto choices = ";" + std::string(line.substr(key.size())) + ";";
        for (const std::string name : {"Release", "Debug", "RelWithDebInfo", "MinSizeRel"}) {
            if (choices.find(";" + name + ";") == choices.npos) continue;
            config = name;
            break;
        }
        return true;
    });
    return config;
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
    const auto name = shell_name();
    // PowerShell 7 and /bin/sh support '&&'; only Windows PowerShell 5.1 needs explicit $? chaining.
    // PowerShell 7 和 /bin/sh 支持 '&&'；仅 Windows PowerShell 5.1 需要显式检查 $?。
    const bool powershell = name == "Windows PowerShell" || name == "PowerShell 7";
    const bool windows_powershell = name == "Windows PowerShell";
    std::vector<VerificationCheck> checks;
    if (regular(root / "CMakeLists.txt") && directory(root / "build")) {
        const auto home = "CMAKE_HOME_DIRECTORY:INTERNAL=" + workspace_detail::utf8(root);
        const auto add_build = [&](const std::string& dir) {
            const auto cache = root / dir / "CMakeCache.txt";
            if (!regular(root / dir / "CTestTestfile.cmake") || !contains_line(cache, home)) return;
            const auto config = powershell ? build_config(cache) : std::string{};
            const auto chain = windows_powershell ? "; if (!$?) { exit 1 }; " : " && ";
            checks.push_back({dir, "cmake --build " + dir + (config.empty() ? "" : " --config " + config) + chain +
                                   "ctest --test-dir " + dir + (config.empty() ? "" : " -C " + config) +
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
        checks.push_back({"pytest", powershell ? "python -m pytest -q" : "python3 -m pytest -q"});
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
