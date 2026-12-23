#include "glob.h"
#include "core/text.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <stdexcept>
#include <string>

namespace mint::workspace_detail {
namespace {

namespace fs = std::filesystem;
constexpr std::size_t max_glob_bytes = 128;
constexpr std::size_t max_brace_alternatives = 16;
constexpr std::size_t max_gitignore_bytes = 64 * 1024;

bool matches_atoms(const std::vector<GlobAtom>& atoms, const std::vector<CharClass>& classes,
                   std::string_view text) {
    if (atoms.empty()) return true;
    const auto n = text.size();
    // Avoid heap allocations for normal workspace paths.
    // 对常规工作区路径使用栈缓冲区，避免高频堆分配。
    constexpr std::size_t stack_limit = 256;
    std::array<unsigned char, stack_limit> stack_prev{};
    std::array<unsigned char, stack_limit> stack_curr{};
    std::vector<unsigned char> heap_prev;
    std::vector<unsigned char> heap_curr;
    unsigned char* prev = stack_prev.data();
    unsigned char* curr = stack_curr.data();
    if (n >= stack_limit) {
        heap_prev.assign(n + 1, 0);
        heap_curr.assign(n + 1, 0);
        prev = heap_prev.data();
        curr = heap_curr.data();
    }
    prev[0] = 1;
    for (const auto& atom : atoms) {
        std::fill_n(curr, n + 1, static_cast<unsigned char>(0));
        switch (atom.kind) {
        case GlobKind::AnyDirs: {
            bool active = false;
            for (std::size_t j = 0; j < n; ++j) {
                if (prev[j]) {
                    curr[j] = 1;
                    active = true;
                }
                if (active && text[j] == '/') curr[j + 1] = 1;
            }
            if (prev[n]) curr[n] = 1;
            break;
        }
        case GlobKind::AnyPath: {
            bool active = false;
            for (std::size_t j = 0; j <= n; ++j) {
                if (prev[j]) active = true;
                curr[j] = static_cast<unsigned char>(active);
            }
            break;
        }
        case GlobKind::AnySegment: {
            bool active = false;
            for (std::size_t j = 0; j <= n; ++j) {
                if (prev[j]) active = true;
                if (active) curr[j] = 1;
                if (j < n && text[j] == '/') active = false;
            }
            break;
        }
        case GlobKind::AnyChar:
            for (std::size_t j = 0; j < n; ++j)
                if (prev[j] && text[j] != '/') curr[j + 1] = 1;
            break;
        case GlobKind::Literal:
            for (std::size_t j = 0; j < n; ++j)
                if (prev[j] && text[j] == atom.ch) curr[j + 1] = 1;
            break;
        case GlobKind::CharClass: {
            const auto& cc = classes[atom.class_index];
            for (std::size_t j = 0; j < n; ++j)
                if (prev[j] && text[j] != '/' && cc.test(static_cast<unsigned char>(text[j])))
                    curr[j + 1] = 1;
            break;
        }
        }
        std::swap(prev, curr);
    }
    return prev[n] != 0;
}

void reject_parent_segments(std::string_view pattern) {
    for (std::size_t pos = 0; pos <= pattern.size();) {
        const auto slash = pattern.find('/', pos);
        const auto part = pattern.substr(pos, slash == pattern.npos ? pattern.size() - pos : slash - pos);
        if (part == "..") throw std::runtime_error("Parent segments are not allowed in glob patterns");
        if (slash == pattern.npos) break;
        pos = slash + 1;
    }
}

std::vector<GlobAtom> compile_branch(std::string_view pattern, std::vector<CharClass>& classes) {
    reject_parent_segments(pattern);
    std::vector<GlobAtom> atoms;
    for (std::size_t i = 0; i < pattern.size();) {
        if (pattern.substr(i).starts_with("**/")) {
            if (atoms.empty() || atoms.back().kind != GlobKind::AnyDirs)
                atoms.push_back({GlobKind::AnyDirs});
            i += 3;
        } else if (pattern.substr(i).starts_with("**")) {
            if (atoms.empty() || atoms.back().kind != GlobKind::AnyPath)
                atoms.push_back({GlobKind::AnyPath});
            i += 2;
        } else if (pattern[i] == '*') {
            if (atoms.empty() || atoms.back().kind != GlobKind::AnySegment)
                atoms.push_back({GlobKind::AnySegment});
            ++i;
        } else if (pattern[i] == '?') {
            atoms.push_back({GlobKind::AnyChar});
            ++i;
        } else if (pattern[i] == '[') {
            CharClass cc;
            ++i;
            if (i < pattern.size() && (pattern[i] == '!' || pattern[i] == '^')) {
                cc.negated = true;
                ++i;
            }
            bool any = false;
            bool closed = false;
            while (i < pattern.size()) {
                if (pattern[i] == ']' && any) {
                    closed = true;
                    ++i;
                    break;
                }
                const auto start = static_cast<unsigned char>(pattern[i++]);
                if (i + 1 < pattern.size() && pattern[i] == '-' && pattern[i + 1] != ']') {
                    ++i;
                    const auto finish = static_cast<unsigned char>(pattern[i++]);
                    if (finish < start) throw std::runtime_error("Invalid glob pattern");
                    for (unsigned ch = start; ch <= finish; ++ch) cc.set(static_cast<unsigned char>(ch));
                } else {
                    cc.set(start);
                }
                any = true;
            }
            if (!closed) throw std::runtime_error("Invalid glob pattern");
            const auto index = classes.size();
            classes.push_back(cc);
            atoms.push_back({GlobKind::CharClass, '\0', index});
        } else {
            atoms.push_back({GlobKind::Literal, pattern[i]});
            ++i;
        }
    }
    return atoms;
}

} // namespace（匿名命名空间）

bool CompiledGlob::matches(std::string_view text) const {
    if (branches.empty()) return true;
    for (const auto& branch : branches) {
        if (matches_atoms(branch, classes, text)) return true;
    }
    return false;
}

CompiledGlob compile_glob(std::string_view pattern) {
    if (pattern.empty()) return {};
    if (pattern.size() > max_glob_bytes || !is_text(pattern) ||
        pattern.find_first_of("\r\n\\") != pattern.npos || pattern.starts_with('/'))
        throw std::runtime_error("Invalid glob pattern");
    // Reject parent directory segments even before matching.
    // 在匹配前拒绝包含父目录跳转的 glob 模式。
    reject_parent_segments(pattern);

    CompiledGlob compiled;
    // Expand a single non-nested {a,b} group into matching branches.
    // 将单层非嵌套的 {a,b} 花括号组展开为多个匹配分支。
    const auto open = pattern.find('{');
    if (open != pattern.npos) {
        const auto close = pattern.find('}', open + 1);
        if (close == pattern.npos) throw std::runtime_error("Invalid glob pattern");
        const auto prefix = pattern.substr(0, open);
        const auto inner = pattern.substr(open + 1, close - open - 1);
        const auto suffix = pattern.substr(close + 1);
        if (inner.empty() || inner.find('{') != inner.npos ||
            suffix.find_first_of("{}") != suffix.npos || prefix.find('}') != prefix.npos)
            throw std::runtime_error("Invalid glob pattern");
        std::size_t pos = 0;
        std::size_t count = 0;
        for (;;) {
            const auto comma = inner.find(',', pos);
            const auto alt = inner.substr(pos, comma == inner.npos ? inner.size() - pos : comma - pos);
            if (alt.empty() || ++count > max_brace_alternatives)
                throw std::runtime_error("Invalid glob pattern");
            std::string expanded;
            expanded.reserve(prefix.size() + alt.size() + suffix.size());
            expanded.append(prefix).append(alt).append(suffix);
            if (expanded.find('/') != expanded.npos) compiled.match_relative = true;
            compiled.branches.push_back(compile_branch(expanded, compiled.classes));
            if (comma == inner.npos) break;
            pos = comma + 1;
        }
        return compiled;
    }
    if (pattern.find('}') != pattern.npos) throw std::runtime_error("Invalid glob pattern");
    compiled.match_relative = pattern.find('/') != pattern.npos;
    compiled.branches.push_back(compile_branch(pattern, compiled.classes));
    return compiled;
}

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
