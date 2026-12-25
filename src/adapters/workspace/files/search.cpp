#include "workspace/workspace.h"
#include "glob.h"
#include "paths.h"
#include "text_file.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <exception>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <regex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace mint {
namespace fs = std::filesystem;
using namespace workspace_detail;

namespace {

constexpr std::size_t max_search_entries = 16384;
constexpr int max_search_depth = 32;
constexpr std::size_t probe_bytes = 4096;
constexpr std::size_t parallel_threshold = 16;
constexpr std::size_t max_search_threads = 8;

using BmhSearcher = std::boyer_moore_horspool_searcher<std::string_view::const_iterator>;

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
              const BmhSearcher* bmh, const std::function<bool()>& cancelled) {
    // Overlap adjacent chunks so a match can span the boundary.
    // 相邻分块保留重叠区域，避免漏掉跨越边界的匹配。
    auto match = [&](std::string_view chunk) {
        if (!case_sensitive) return find_case_insensitive(chunk, pattern) != chunk.npos;
        if (bmh) return std::search(chunk.begin(), chunk.end(), *bmh) != chunk.end();
        return chunk.find(pattern) != chunk.npos;
    };
    while (text.size() > chunk_bytes) {
        check_cancelled(cancelled);
        if (match(text.substr(0, chunk_bytes + pattern.size() - 1))) return true;
        text.remove_prefix(chunk_bytes);
    }
    return match(text);
}

bool try_consume(std::atomic<std::size_t>& remaining, std::size_t bytes) noexcept {
    auto current = remaining.load(std::memory_order_relaxed);
    while (current >= bytes) {
        if (remaining.compare_exchange_weak(current, current - bytes, std::memory_order_relaxed))
            return true;
    }
    return false;
}

// Atomic search budget variant of load_text so parallel workers share the 16 MiB cap without false truncation.
// 原子预算版文本读取函数，让并行搜索线程安全共享 16 MiB 总预算且不产生误截断。
std::string load_text_atomic(const fs::path& path, const std::function<bool()>& cancelled,
                             std::atomic<std::size_t>& remaining, std::atomic<bool>& truncated) {
    check_cancelled(cancelled);
    const auto file_size = fs::file_size(path);
    const auto first = file_size > probe_bytes ? probe_bytes : static_cast<std::size_t>(file_size);
    if (!try_consume(remaining, first)) {
        truncated.store(true, std::memory_order_relaxed);
        return {};
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        remaining.fetch_add(first, std::memory_order_relaxed);
        throw std::runtime_error("Cannot open file");
    }
    const auto read_chunk = [&](char* dest, std::size_t bytes) {
        check_cancelled(cancelled);
        file.read(dest, static_cast<std::streamsize>(bytes));
        const auto got = static_cast<std::size_t>(file.gcount());
        if (got < bytes) remaining.fetch_add(bytes - got, std::memory_order_relaxed);
        if (!file) throw std::runtime_error("Failed to read file");
    };
    std::string text(first, '\0');
    read_chunk(text.data(), first);
    bool valid = is_text(text, first < file_size);
    if (valid && first < file_size) {
        const auto extra = static_cast<std::size_t>(file_size) - first;
        if (file_size > max_file || !try_consume(remaining, extra)) {
            truncated.store(true, std::memory_order_relaxed);
            return {};
        }
        const auto size = static_cast<std::size_t>(file_size);
        text.resize(size);
        for (auto pos = first; pos < size; pos += chunk_bytes) {
            const auto take = std::min(chunk_bytes, size - pos);
            check_cancelled(cancelled);
            file.read(text.data() + pos, static_cast<std::streamsize>(take));
            const auto got = static_cast<std::size_t>(file.gcount());
            if (got < take) remaining.fetch_add(take - got, std::memory_order_relaxed);
            if (!file) throw std::runtime_error("Failed to read file");
        }
        valid = valid_file_text(text, cancelled);
    }
    if (!valid) return {};
    return text;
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
        const auto type = entry_type(*it, error);
        const bool is_dir = type == fs::file_type::directory;
        bool ignored = false;
        for (const auto& [depth, gi] : ignore_stack)
            ignored = gi.apply(rel, name, is_dir, ignored);
        if (error) {
            truncated = true;
            it.disable_recursion_pending();
        } else if (!visible(name) || type == fs::file_type::symlink || ignored ||
                   (is_dir && build_directory(name))) {
            it.disable_recursion_pending();
        } else if (is_dir && it.depth() >= max_search_depth) {
            truncated = true;
            it.disable_recursion_pending();
        } else if (is_dir) {
            push_ignore(it.depth(), it->path(), rel);
        } else if (type == fs::file_type::regular) {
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

struct FileSearchSlot {
    std::string output;
    std::size_t matches = 0;
    bool truncated = false;
    bool matched = false;
};

struct SearchCandidate {
    fs::path path;
    std::string rel_name;
};

FileSearchSlot scan_file_text(const std::string& rel_name, const std::string& text,
                              std::string_view pattern, const std::regex* compiled_regex,
                              const BmhSearcher* bmh, const SearchOptions& options,
                              std::size_t remaining_limit, std::size_t payload_cap,
                              const std::function<bool()>& cancelled) {
    FileSearchSlot slot;
    // Most files do not match. Only split lines when there is a candidate.
    // 多数文件不含目标文本，只对可能匹配的文件逐行检查。
    if (!compiled_regex && !contains(text, pattern, options.case_sensitive, bmh, cancelled))
        return slot;

    const auto matches_line = [&](std::string_view line_text) {
        if (compiled_regex) return std::regex_search(line_text.begin(), line_text.end(), *compiled_regex);
        return contains(line_text, pattern, options.case_sensitive, bmh, cancelled);
    };

    if (options.mode == SearchMode::FilesWithMatches) {
        if (!compiled_regex) {
            slot.matched = true;
            slot.matches = 1;
            slot.output = rel_name + "\n";
            return slot;
        }
        Lines line{text};
        while (line.next(cancelled)) {
            if (matches_line(line.text)) {
                slot.matched = true;
                slot.matches = 1;
                slot.output = rel_name + "\n";
                return slot;
            }
        }
        return slot;
    }

    if (options.mode == SearchMode::Count) {
        std::size_t count = 0;
        Lines line{text};
        while (line.next(cancelled)) {
            if (matches_line(line.text)) ++count;
        }
        if (count > 0) {
            slot.matched = true;
            slot.matches = count;
            slot.output = rel_name + ": " + std::to_string(count) + "\n";
        }
        return slot;
    }

    if (options.context_lines == 0) {
        Lines line{text};
        while (line.next(cancelled)) {
            if (!matches_line(line.text)) continue;
            const auto prefix = rel_name + ":" + std::to_string(line.number) + ": ";
            if (line.text.size() > max_line) {
                slot.truncated = true;
                continue;
            }
            if (slot.matches == remaining_limit || slot.output.size() + prefix.size() + line.text.size() + 1 > payload_cap) {
                slot.truncated = true;
                return slot;
            }
            slot.output.append(prefix).append(line.text).push_back('\n');
            ++slot.matches;
            slot.matched = true;
        }
        return slot;
    }

    std::vector<std::string_view> lines;
    Lines line{text};
    while (line.next(cancelled)) lines.push_back(line.text);
    std::vector<std::size_t> hit_indices;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!matches_line(lines[i])) continue;
        if (hit_indices.size() >= remaining_limit) {
            slot.truncated = true;
            break;
        }
        hit_indices.push_back(i);
    }
    if (hit_indices.empty()) return slot;
    slot.matched = true;
    std::vector<unsigned char> is_hit(lines.size(), 0);
    std::vector<unsigned char> emit(lines.size(), 0);
    const auto ctx = options.context_lines;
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
            slot.truncated = true;
            continue;
        }
        if (slot.output.size() + prefix.size() + lines[i].size() + 1 > payload_cap) {
            slot.truncated = true;
            slot.matches = hit_indices.size();
            return slot;
        }
        slot.output.append(prefix).append(lines[i]).push_back('\n');
    }
    slot.matches = hit_indices.size();
    return slot;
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
    // Allow explicit paths inside build directories; child traversal still skips build_directory().
    // 允许用户显式指定构建目录内的路径；从父目录递归遍历时仍会跳过构建目录。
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
    const std::string_view pattern_view(pattern);
    std::optional<BmhSearcher> bmh;
    if (!compiled_regex && search_options.case_sensitive && pattern_view.size() >= 4) {
        bmh.emplace(pattern_view.begin(), pattern_view.end());
    }
    const BmhSearcher* bmh_ptr = bmh ? &*bmh : nullptr;
    const std::regex* regex_ptr = compiled_regex ? &*compiled_regex : nullptr;
    const auto glob = compile_glob(search_options.glob);

    const auto base = resolve(relative, cancelled);
    const bool directory = fs::is_directory(base);
    // Allow explicit paths inside build directories; child traversal still skips build_directory().
    // 允许用户显式指定构建目录内的路径；从父目录递归遍历时仍会跳过构建目录。
    SearchBudget budget;
    const auto files = search_files(root_path(), base, budget.truncated, cancelled);

    std::vector<SearchCandidate> candidates;
    candidates.reserve(files.size());
    for (const auto& file : files) {
        const auto rel_name = utf8(file.lexically_relative(root_path()));
        if (!glob.empty()) {
            const auto leaf = glob.match_relative ? std::string{} : utf8(file.filename());
            if (!glob.matches(glob.match_relative ? std::string_view(rel_name) : std::string_view(leaf))) continue;
        }
        candidates.push_back({file, std::move(rel_name)});
    }

    std::size_t emitted = 0;
    std::string result;
    const auto append_slot = [&](const SearchCandidate& candidate, const FileSearchSlot& slot) -> bool {
        if (slot.truncated) budget.truncated = true;
        if (!slot.matched) return true;
        if (search_options.mode != SearchMode::Content) {
            if (emitted == limit || result.size() + slot.output.size() > max_payload) {
                budget.truncated = true;
                return false;
            }
            result.append(slot.output);
            ++emitted;
            return true;
        }
        if (emitted + slot.matches > limit || result.size() + slot.output.size() > max_payload) {
            if (emitted < limit && (slot.matches > limit - emitted || result.size() + slot.output.size() > max_payload)) {
                // Re-scan only the boundary file with the exact remaining limits so output matches serial scanning.
                // 仅对边界文件按剩余上限重新扫描，保证并行输出与串行扫描完全一致。
                try {
                    std::string text = load_text(candidate.path, cancelled);
                    const auto trimmed = scan_file_text(candidate.rel_name, text, pattern_view, regex_ptr, bmh_ptr,
                                                        search_options, limit - emitted, max_payload - result.size(),
                                                        cancelled);
                    result.append(trimmed.output);
                } catch (const Cancelled&) {
                    throw;
                } catch (const std::runtime_error&) {
                    if (!directory) throw;
                }
            }
            budget.truncated = true;
            return false;
        }
        result.append(slot.output);
        emitted += slot.matches;
        return !(emitted >= limit && budget.truncated);
    };

    if (candidates.size() < parallel_threshold) {
        for (const auto& candidate : candidates) {
            if (!budget.remaining) {
                budget.truncated = true;
                break;
            }
            std::string text;
            try {
                text = load_text(candidate.path, cancelled, &budget);
            } catch (const Cancelled&) {
                throw;
            } catch (const std::runtime_error&) {
                // A file may disappear between directory traversal and the read.
                // 从遍历目录到读取文件之间，文件可能已被删除。
                if (!directory) throw;
                budget.truncated = true;
                continue;
            }
            const auto remaining_limit = search_options.mode == SearchMode::Content ? (limit - emitted) : limit;
            const auto payload_cap = max_payload > result.size() ? max_payload - result.size() : 0;
            const auto slot = scan_file_text(candidate.rel_name, text, pattern_view, regex_ptr, bmh_ptr,
                                             search_options, remaining_limit, payload_cap, cancelled);
            if (!append_slot(candidate, slot)) return result + "[search truncated]\n";
        }
    } else {
        // Scan files concurrently into per-file slots, then merge in sorted path order.
        // 使用多线程并行扫描各文件并写入独立槽位，最后按排序路径合并以保持确定性输出。
        const auto thread_count = std::min({candidates.size(), max_search_threads,
                                            std::size_t{std::max(1u, std::thread::hardware_concurrency())}});
        std::vector<FileSearchSlot> slots(candidates.size());
        std::atomic<std::size_t> next_index{0};
        std::atomic<std::size_t> remaining_bytes{max_search_bytes};
        std::atomic<bool> truncated{budget.truncated};
        std::atomic<bool> stop{false};
        std::mutex cancel_mutex;
        std::mutex error_mutex;
        std::exception_ptr first_error;

        const auto wrapped_cancel = [&]() {
            if (stop.load(std::memory_order_relaxed)) return true;
            if (!cancelled) return false;
            const std::lock_guard lock(cancel_mutex);
            if (stop.load(std::memory_order_relaxed)) return true;
            if (cancelled()) {
                stop.store(true, std::memory_order_relaxed);
                return true;
            }
            return false;
        };

        auto worker = [&]() {
            for (;;) {
                if (stop.load(std::memory_order_relaxed)) return;
                const auto idx = next_index.fetch_add(1, std::memory_order_relaxed);
                if (idx >= candidates.size()) return;
                const auto& candidate = candidates[idx];
                try {
                    if (remaining_bytes.load(std::memory_order_relaxed) == 0) {
                        truncated.store(true, std::memory_order_relaxed);
                        return;
                    }
                    const auto text = load_text_atomic(candidate.path, wrapped_cancel, remaining_bytes, truncated);
                    if (text.empty()) continue;
                    slots[idx] = scan_file_text(candidate.rel_name, text, pattern_view, regex_ptr, bmh_ptr,
                                                search_options, limit, max_payload, wrapped_cancel);
                } catch (const Cancelled&) {
                    stop.store(true, std::memory_order_relaxed);
                    const std::lock_guard lock(error_mutex);
                    if (!first_error) first_error = std::current_exception();
                    return;
                } catch (const std::runtime_error&) {
                    if (!directory) {
                        stop.store(true, std::memory_order_relaxed);
                        const std::lock_guard lock(error_mutex);
                        if (!first_error) first_error = std::current_exception();
                        return;
                    }
                    truncated.store(true, std::memory_order_relaxed);
                }
            }
        };

        std::vector<std::thread> threads;
        threads.reserve(thread_count);
        for (std::size_t t = 0; t < thread_count; ++t) threads.emplace_back(worker);
        for (auto& t : threads) t.join();
        if (first_error) std::rethrow_exception(first_error);
        budget.truncated = truncated.load(std::memory_order_relaxed);

        for (std::size_t i = 0; i < candidates.size(); ++i) {
            if (!append_slot(candidates[i], slots[i])) return result + "[search truncated]\n";
        }
    }

    if (budget.truncated) result += "[search truncated]\n";
    return result.empty() ? "No matches.\n" : result;
}

} // namespace mint（命名空间结束）
