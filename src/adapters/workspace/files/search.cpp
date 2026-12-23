#include "workspace/workspace.h"
#include "glob.h"
#include "paths.h"
#include "text_file.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <regex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint {
namespace fs = std::filesystem;
using namespace workspace_detail;

namespace {

constexpr std::size_t max_search_entries = 16384;
constexpr int max_search_depth = 32;

char fold_ascii(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

std::size_t find_case_insensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.size() > haystack.size()) return haystack.npos;
    const auto first = fold_ascii(needle[0]);
    const auto last = haystack.size() - needle.size();
    for (std::size_t i = 0; i <= last; ++i) {
        if (fold_ascii(haystack[i]) != first) continue;
        std::size_t j = 1;
        while (j < needle.size() && fold_ascii(haystack[i + j]) == fold_ascii(needle[j])) ++j;
        if (j == needle.size()) return i;
    }
    return haystack.npos;
}

bool contains(std::string_view text, std::string_view pattern, bool case_sensitive,
              const std::function<bool()>& cancelled) {
    // Overlap adjacent chunks so a match can span the boundary.
    // 相邻分块保留重叠区域，避免漏掉跨越边界的匹配。
    auto match = [&](std::string_view chunk) {
        return case_sensitive ? chunk.find(pattern) != chunk.npos
                              : find_case_insensitive(chunk, pattern) != chunk.npos;
    };
    while (text.size() > chunk_bytes) {
        check_cancelled(cancelled);
        if (match(text.substr(0, chunk_bytes + pattern.size() - 1))) return true;
        text.remove_prefix(chunk_bytes);
    }
    return match(text);
}

std::vector<fs::path> search_files(const fs::path& root, const fs::path& base, bool& truncated,
                                   const std::function<bool()>& cancelled) {
    if (fs::is_regular_file(base)) return {base};
    if (!fs::is_directory(base)) throw std::runtime_error("Expected a regular file or directory");
    // Seed ignore rules along the ancestor chain from root down to base.
    // 先加载从根目录到搜索起点之间各级目录的 .gitignore 规则。
    std::vector<std::pair<int, GitIgnore>> ignore_stack;
    auto push_ignore = [&](int depth, const fs::path& dir, std::string_view rel_prefix) {
        auto gi = load_gitignore(dir, rel_prefix);
        if (!gi.empty()) ignore_stack.emplace_back(depth, std::move(gi));
    };
    push_ignore(-1, root, {});
    fs::path walk = root;
    const auto base_rel = base.lexically_relative(root);
    if (!base_rel.empty() && base_rel != ".") {
        for (const auto& part : base_rel) {
            if (part.empty() || part == ".") continue;
            walk /= part;
            push_ignore(-1, walk, utf8(walk.lexically_relative(root)));
        }
    }
    std::vector<fs::path> files;
    std::size_t visited = 0;
    const auto options = fs::directory_options::skip_permission_denied;
    std::error_code init_error;
    fs::recursive_directory_iterator it(base, options, init_error), end;
    if (init_error) {
        truncated = true;
        return files;
    }
    for (; it != end;) {
        check_cancelled(cancelled);
        if (++visited > max_search_entries) {
            truncated = true;
            break;
        }
        while (!ignore_stack.empty() && ignore_stack.back().first >= it.depth())
            ignore_stack.pop_back();
        const auto name = utf8(it->path().filename());
        const auto rel = utf8(it->path().lexically_relative(root));
        std::error_code error;
        const auto status = it->symlink_status(error);
        const bool is_dir = !error && fs::is_directory(status);
        bool ignored = false;
        for (const auto& [depth, gi] : ignore_stack)
            ignored = gi.apply(rel, name, is_dir, ignored);
        if (error) {
            truncated = true;
            it.disable_recursion_pending();
        } else if (!visible(name) || fs::is_symlink(status) || ignored ||
                   (is_dir && build_directory(name))) {
            it.disable_recursion_pending();
        } else if (is_dir && it.depth() >= max_search_depth) {
            truncated = true;
            it.disable_recursion_pending();
        } else if (is_dir) {
            push_ignore(it.depth(), it->path(), rel);
        } else if (fs::is_regular_file(status)) {
            files.push_back(it->path());
        }
        // Use non-throwing increment so unreadable subtrees truncate cleanly.
        // 使用无异常递增，避免无法读取的子目录中断整个搜索。
        std::error_code step_error;
        it.increment(step_error);
        if (step_error) {
            truncated = true;
            if (it == end) break;
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

} // namespace（匿名命名空间）

std::vector<std::string> Workspace::list_paths(std::size_t limit,
                                              const std::function<bool()>& cancelled) const {
    if (!limit) return {};
    bool truncated = false;
    const auto files = search_files(root_path(), root_path(), truncated, cancelled);
    std::vector<std::string> paths;
    paths.reserve(std::min(limit, files.size()));
    for (const auto& file : files) {
        if (paths.size() >= limit) break;
        const auto rel = utf8(file.lexically_relative(root_path()));
        if (!rel.empty() && rel.find_first_of(" \t\r\n") == rel.npos) paths.push_back(rel);
    }
    return paths;
}

std::string Workspace::find_files(const std::string& relative, const std::string& glob_pattern,
                                   std::size_t limit, const std::function<bool()>& cancelled) const {
    if (!limit || limit > 500) throw std::runtime_error("Expected limit in 1..500");
    const auto glob = compile_glob(glob_pattern);
    const auto base = resolve(relative, cancelled);
    const bool directory = fs::is_directory(base);
    const auto dir = directory ? base : base.parent_path();
    for (const auto& part : dir.lexically_relative(root_path())) {
        if (build_directory(utf8(part))) return "No files found.\n";
    }
    bool truncated = false;
    const auto files = search_files(root_path(), base, truncated, cancelled);
    std::size_t count = 0;
    std::string result;
    for (const auto& file : files) {
        const auto rel_name = utf8(file.lexically_relative(root_path()));
        if (!glob.empty()) {
            const auto leaf = glob.match_relative ? std::string{} : utf8(file.filename());
            if (!glob.matches(glob.match_relative ? std::string_view(rel_name) : std::string_view(leaf))) continue;
        }
        if (count == limit || result.size() + rel_name.size() + 1 > max_payload)
            return result + "[results truncated]\n";
        result.append(rel_name).push_back('\n');
        ++count;
    }
    if (truncated) result += "[results truncated]\n";
    return result.empty() ? "No files found.\n" : result;
}

namespace {

// Reject deeply nested groups and quantified groups with inner quantifiers to prevent ReDoS.
// 拒绝过深分组及内部含量词的重复分组，避免正则回溯攻击（ReDoS）。
void validate_regex_safety(std::string_view pattern) {
    constexpr std::size_t max_depth = 8;
    std::vector<bool> group_quantified;
    bool in_class = false;
    bool last_group_quantified = false;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        const char ch = pattern[i];
        if (ch == '\\') {
            last_group_quantified = false;
            if (i + 1 < pattern.size()) ++i;
            continue;
        }
        if (in_class) {
            if (ch == ']') in_class = false;
            continue;
        }
        if (ch == '[') {
            last_group_quantified = false;
            in_class = true;
            continue;
        }
        if (ch == '(') {
            last_group_quantified = false;
            group_quantified.push_back(false);
            if (group_quantified.size() > max_depth)
                throw std::runtime_error("Regular expression nesting exceeds limit (8).");
            continue;
        }
        if (ch == ')') {
            if (!group_quantified.empty()) {
                const bool inner = group_quantified.back();
                group_quantified.pop_back();
                last_group_quantified = inner;
                if (inner && !group_quantified.empty()) group_quantified.back() = true;
            } else {
                last_group_quantified = false;
            }
            continue;
        }
        bool is_quantifier = (ch == '*' || ch == '+' || ch == '?');
        if (ch == '{' && i + 1 < pattern.size() &&
            std::isdigit(static_cast<unsigned char>(pattern[i + 1]))) {
            is_quantifier = true;
        }
        if (is_quantifier) {
            if (last_group_quantified)
                throw std::runtime_error("Potentially unsafe nested quantifier in regular expression.");
            if (!group_quantified.empty()) group_quantified.back() = true;
            last_group_quantified = false;
            continue;
        }
        last_group_quantified = false;
    }
}

} // namespace（匿名命名空间）

std::string Workspace::search(const std::string& relative, const std::string& pattern,
                              std::size_t limit, const std::function<bool()>& cancelled,
                              const SearchOptions& search_options) const {
    if (!limit || limit > 100) throw std::runtime_error("Expected limit in 1..100");
    if (search_options.context_lines > 5) throw std::runtime_error("Expected context_lines in 0..5");
    if (pattern.empty() || pattern.size() > 256 || !is_text(pattern) ||
        pattern.find_first_of("\r\n") != pattern.npos)
        throw std::runtime_error("Expected a single-line pattern of 1..256 bytes");
    std::optional<std::regex> compiled_regex;
    if (search_options.regex) {
        validate_regex_safety(pattern);
        auto flags = std::regex_constants::ECMAScript;
        if (!search_options.case_sensitive) flags |= std::regex_constants::icase;
        try {
            compiled_regex.emplace(pattern.begin(), pattern.end(), flags);
        } catch (const std::regex_error&) {
            throw std::runtime_error("Invalid regular expression pattern.");
        }
    }
    const auto matches_line = [&](std::string_view text) {
        if (compiled_regex) return std::regex_search(text.begin(), text.end(), *compiled_regex);
        return contains(text, pattern, search_options.case_sensitive, cancelled);
    };
    const auto glob = compile_glob(search_options.glob);

    const auto base = resolve(relative, cancelled);
    const bool directory = fs::is_directory(base);
    const auto dir = directory ? base : base.parent_path();
    for (const auto& part : dir.lexically_relative(root_path())) {
        if (build_directory(utf8(part))) return "No matches.\n";
    }
    SearchBudget budget;
    const auto files = search_files(root_path(), base, budget.truncated, cancelled);
    std::size_t matches = 0;
    std::string result;
    for (const auto& file : files) {
        const auto rel_name = utf8(file.lexically_relative(root_path()));
        if (!glob.empty()) {
            const auto target = glob.match_relative ? std::string_view(rel_name) : std::string_view{};
            const auto leaf = glob.match_relative ? std::string{} : utf8(file.filename());
            if (!glob.matches(glob.match_relative ? target : std::string_view(leaf))) continue;
        }
        if (!budget.remaining) {
            budget.truncated = true;
            break;
        }
        std::string text;
        try {
            text = load_text(file, cancelled, &budget);
        } catch (const Cancelled&) {
            throw;
        } catch (const std::runtime_error&) {
            // A file may disappear between directory traversal and the read.
            // 从遍历目录到读取文件之间，文件可能已被删除。
            if (!directory) throw;
            budget.truncated = true;
            continue;
        }
        // Most files do not match. Only split lines when there is a candidate.
        // 多数文件不含目标文本，只对可能匹配的文件逐行检查。
        if (!compiled_regex && !contains(text, pattern, search_options.case_sensitive, cancelled)) continue;
        if (search_options.context_lines == 0) {
            Lines line{text};
            while (line.next(cancelled)) {
                if (!matches_line(line.text)) continue;
                const auto prefix = rel_name + ":" + std::to_string(line.number) + ": ";
                if (line.text.size() > max_line) {
                    budget.truncated = true;
                    continue;
                }
                if (matches == limit || result.size() + prefix.size() + line.text.size() + 1 > max_payload)
                    return result + "[search truncated]\n";
                result.append(prefix).append(line.text).push_back('\n');
                ++matches;
            }
            continue;
        }
        std::vector<std::string_view> lines;
        Lines line{text};
        while (line.next(cancelled)) lines.push_back(line.text);
        std::vector<std::size_t> hit_indices;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (!matches_line(lines[i])) continue;
            if (matches + hit_indices.size() >= limit) {
                budget.truncated = true;
                break;
            }
            hit_indices.push_back(i);
        }
        if (hit_indices.empty()) continue;
        std::vector<unsigned char> is_hit(lines.size(), 0);
        std::vector<unsigned char> emit(lines.size(), 0);
        const auto ctx = search_options.context_lines;
        for (const auto idx : hit_indices) {
            is_hit[idx] = 1;
            const auto from = idx > ctx ? idx - ctx : 0;
            const auto to = std::min(lines.size() - 1, idx + ctx);
            for (std::size_t k = from; k <= to; ++k) emit[k] = 1;
        }
        for (std::size_t i = 0; i < lines.size(); ++i) {
            if (!emit[i]) continue;
            const char sep = is_hit[i] ? ':' : '-';
            const auto prefix = rel_name + sep + std::to_string(i + 1) + sep + " ";
            if (lines[i].size() > max_line) {
                budget.truncated = true;
                continue;
            }
            if (result.size() + prefix.size() + lines[i].size() + 1 > max_payload)
                return result + "[search truncated]\n";
            result.append(prefix).append(lines[i]).push_back('\n');
        }
        matches += hit_indices.size();
        if (matches >= limit && budget.truncated)
            return result + "[search truncated]\n";
    }
    if (budget.truncated) result += "[search truncated]\n";
    return result.empty() ? "No matches.\n" : result;
}

} // namespace mint（命名空间结束）
