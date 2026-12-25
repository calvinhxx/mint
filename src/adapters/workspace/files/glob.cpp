#include "glob.h"

#include <fstream>
#include <stdexcept>
#include <string>

namespace mint::workspace_detail {
namespace {

namespace fs = std::filesystem;
constexpr std::size_t max_gitignore_bytes = 64 * 1024;

} // namespace（匿名命名空间）

bool GitIgnore::apply(std::string_view rel_path, std::string_view name, bool is_dir, bool current) const {
    for (const auto& rule : rules_) {
        if (rule.dir_only && !is_dir) continue;
        std::string_view local_rel = rel_path;
        if (!rule.prefix.empty()) {
            if (!rel_path.starts_with(rule.prefix) || rel_path.size() <= rule.prefix.size() ||
                rel_path[rule.prefix.size()] != '/') continue;
            local_rel = rel_path.substr(rule.prefix.size() + 1);
        }
        const auto target = rule.anchored ? local_rel : name;
        if (rule.glob.matches(target)) current = !rule.negated;
    }
    return current;
}

bool GitIgnore::ignored(std::string_view rel_path, std::string_view name, bool is_dir) const {
    return apply(rel_path, name, is_dir, false);
}

GitIgnore load_gitignore(const fs::path& directory, std::string_view rel_prefix) {
    GitIgnore ignore;
    const auto path = directory / ".gitignore";
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec || fs::is_symlink(status) || !fs::is_regular_file(status)) return ignore;
    const auto size = fs::file_size(path, ec);
    if (ec || size > max_gitignore_bytes) return ignore;
    std::ifstream file(path, std::ios::binary);
    if (!file) return ignore;
    std::string line;
    while (std::getline(file, line)) {
        if (line.ends_with('\r')) line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        bool negated = false;
        if (line.front() == '!') {
            negated = true;
            line.erase(0, 1);
        }
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty()) continue;
        bool dir_only = false;
        if (line.ends_with('/')) {
            dir_only = true;
            line.pop_back();
        }
        if (line.empty()) continue;
        bool anchored = false;
        if (line.front() == '/') {
            anchored = true;
            line.erase(0, 1);
        } else if (line.find('/') != line.npos) {
            anchored = true;
        }
        if (line.empty()) continue;
        try {
            ignore.rules_.push_back({compile_glob(line), std::string(rel_prefix), anchored, dir_only, negated});
        } catch (const std::runtime_error&) {
            // Skip malformed or unsupported .gitignore entries without failing search.
            // 跳过格式不支持的 .gitignore 条目，避免中断搜索。
        }
    }
    return ignore;
}

} // namespace mint::workspace_detail（命名空间结束）
