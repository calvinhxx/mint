#include "workspace/workspace.h"
#include "checkpoint_diff.h"
#include "edit_history.h"
#include "files/paths.h"
#include "files/text_file.h"
#include "core/cancellation.h"
#include "core/hash.h"
#include "core/text.h"
#include "core/tool.h"

#include <algorithm>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint {
namespace fs = std::filesystem;
namespace {

constexpr std::size_t max_fragment = 64 * 1024;
constexpr std::size_t max_create_fragment = 256 * 1024;
constexpr std::size_t max_preview_lines = 800;
constexpr std::size_t max_create_lines = 4000;
constexpr std::size_t max_create_preview_lines = 600;
constexpr std::size_t max_changed_lines = 1200;
constexpr std::size_t max_replacements = 500;

struct EditMatch {
    std::size_t pos;
    std::size_t length;
    std::string replacement;
};

struct MatchLine {
    std::string_view body;
    std::ptrdiff_t indent = 0;
};

MatchLine match_line(std::string_view text, bool shift) {
    const auto end = text.find_last_not_of(" \t");
    if (end == text.npos) return {};
    text = text.substr(0, end + 1);
    if (!shift) return {text};
    const auto indent = text.find_first_not_of(' ');
    return {text.substr(indent), static_cast<std::ptrdiff_t>(indent)};
}

std::string reindent(std::string_view text, std::ptrdiff_t delta) {
    if (!delta) return std::string(text);
    std::string out;
    while (!text.empty()) {
        const auto nl = text.find('\n');
        auto line = text.substr(0, nl == text.npos ? text.size() : nl + 1);
        text.remove_prefix(line.size());
        const auto first = line.find_first_not_of(' ');
        if (line.find_first_not_of(" \t\r\n") != line.npos) {
            const auto spaces = static_cast<std::ptrdiff_t>(first) + delta;
            if (line[first] == '\t' || spaces < 0)
                throw std::runtime_error("Cannot safely reindent this edit. Read the current file first.");
            line.remove_prefix(first);
            if (static_cast<std::size_t>(spaces) > max_fragment - out.size())
                throw std::runtime_error("Reindented edit exceeds 64 KiB.");
            out.append(static_cast<std::size_t>(spaces), ' ');
        }
        if (line.size() > max_fragment - out.size())
            throw std::runtime_error("Reindented edit exceeds 64 KiB.");
        out.append(line);
    }
    return out;
}

// Compare whole lines. Keep only one candidate window, even for files with millions of empty lines.
// 按整行比较。即便原文件含有数百万个空行，也只保留一个候选窗口。
std::optional<EditMatch> find_line_match(std::string_view original, std::string_view old_text,
                                         std::string_view new_text, bool shift, const std::string& suffix) {
    std::vector<MatchLine> pattern;
    std::size_t nonblank = 0;
    workspace_detail::Lines needle{old_text};
    while (needle.next({})) {
        const auto line = match_line(needle.text, shift);
        if (!line.body.empty()) ++nonblank;
        if (pattern.size() == max_preview_lines || (shift && line.body.starts_with('\t'))) return {};
        pattern.push_back(line);
    }
    if (nonblank < (shift ? 2u : 1u)) return {};

    // Relative indentation changes identify a uniform shift. The first nonblank has no predecessor.
    // 相邻非空行的缩进差可识别统一缩进偏移。第一个非空行没有前驱。
    const auto first = static_cast<std::size_t>(std::ranges::find_if(pattern, [](const auto& line) {
        return !line.body.empty();
    }) - pattern.begin());
    std::vector<std::ptrdiff_t> offsets(pattern.size());
    std::ptrdiff_t previous = 0;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i].body.empty()) continue;
        offsets[i] = pattern[i].indent - previous;
        previous = pattern[i].indent;
    }
    const auto last_indent = previous;
    // Reuse matching prefixes instead of rescanning repetitive lines for every possible start.
    // 复用已匹配的前缀，避免在每个候选起点重新扫描重复行。
    std::vector<std::size_t> prefix(pattern.size());
    const auto advance = [&](std::size_t count, const MatchLine& line, std::ptrdiff_t offset) {
        while (pattern[count].body != line.body || (count > first && offsets[count] != offset)) {
            if (!count) return std::size_t{0};
            count = prefix[count - 1];
        }
        return count + 1;
    };
    for (std::size_t i = 1; i < pattern.size(); ++i)
        prefix[i] = advance(prefix[i - 1], pattern[i], offsets[i]);

    std::vector<std::size_t> starts(pattern.size());
    workspace_detail::Lines lines{original};
    std::size_t count = 0;
    std::optional<EditMatch> found;
    std::ptrdiff_t delta = 0;
    previous = 0;
    while (!lines.remaining.empty()) {
        const auto start = original.size() - lines.remaining.size();
        starts[lines.number % starts.size()] = start;
        lines.next({});
        const auto line = match_line(lines.text, shift);
        count = advance(count, line, line.body.empty() ? 0 : line.indent - previous);
        if (!line.body.empty()) previous = line.indent;
        if (count != pattern.size()) continue;
        count = prefix.back();
        const auto end = old_text.ends_with('\n') ? original.size() - lines.remaining.size()
                                                 : start + lines.text.size();
        if (old_text.ends_with('\n') && original[end - 1] != '\n') continue;
        if (found) throw std::runtime_error("Ambiguous edit" + suffix + ". Include more surrounding text.");
        const auto pos = starts[lines.number % starts.size()];
        found = EditMatch{pos, end - pos, {}};
        delta = previous - last_indent;
    }
    if (found) found->replacement = reindent(new_text, delta);
    return found;
}

EditMatch match_edit(std::string_view original, std::string_view old_text, std::string_view new_text,
                     const std::string& suffix = {}) {
    if (const auto pos = original.find(old_text); pos != original.npos) {
        if (!original.empty() && original.find(old_text, pos + 1) != original.npos)
            throw std::runtime_error("Ambiguous edit" + suffix + ". Include more surrounding text.");
        return {pos, old_text.size(), std::string(new_text)};
    }
    for (bool shift : {false, true}) {
        if (auto match = find_line_match(original, old_text, new_text, shift, suffix)) {
            if (original.substr(match->pos, match->length) == match->replacement)
                throw std::runtime_error("Edit" + suffix + " would make no change.");
            return std::move(*match);
        }
    }
    throw std::runtime_error("Text not found" + suffix + ". Read the current file first.");
}

bool validate_line_endings(std::string_view source) {
    const bool crlf = source.find('\r') != source.npos;
    if (crlf) {
        for (std::size_t i = 0; i < source.size(); ++i) {
            if ((source[i] == '\r' && !source.substr(i).starts_with("\r\n")) ||
                (source[i] == '\n' && (!i || source[i - 1] != '\r')))
                throw std::runtime_error("Mixed or unsupported line endings");
        }
    }
    return crlf;
}

void validate_edit_path(const std::string& name) {
    if (name.size() > 1024 || name.find('\t') != name.npos || name.ends_with('/') || name.ends_with("/."))
        throw std::runtime_error("Invalid edit path");
}

// Keep line endings consistent with files whose lines all use CRLF.
// 对统一使用 CRLF 的文件，替换文本沿用原来的换行格式。
std::string line_endings(std::string_view text, bool crlf) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            if (!text.substr(i).starts_with("\r\n")) throw std::runtime_error("Bare carriage return in edit");
            continue;
        }
        if (crlf && text[i] == '\n') out += '\r';
        out += text[i];
    }
    return out;
}

std::size_t line_count(std::string_view text) {
    const auto breaks = std::count(text.begin(), text.end(), '\n');
    return static_cast<std::size_t>(breaks) + (!text.empty() && !text.ends_with('\n'));
}

std::size_t count_changed_lines(std::string_view preview) {
    std::size_t changed = 0;
    std::size_t pos = 0;
    while (pos < preview.size()) {
        const auto nl = preview.find('\n', pos);
        const auto line = preview.substr(pos, nl == preview.npos ? preview.size() - pos : nl - pos);
        if ((line.starts_with('+') && !line.starts_with("+++ ")) ||
            (line.starts_with('-') && !line.starts_with("--- "))) {
            ++changed;
        }
        if (nl == preview.npos) break;
        pos = nl + 1;
    }
    return changed;
}

void append_lines(std::string& diff, std::string_view text, char marker,
                  std::size_t limit = std::string_view::npos) {
    while (!text.empty()) {
        if (!limit) {
            diff += "+... [" + std::to_string(line_count(text)) + " additional lines in new file] ...\n";
            return;
        }
        const auto end = text.find('\n');
        --limit;
        diff += marker;
        diff += text.substr(0, end);
        diff += '\n';
        if (end == text.npos) {
            diff += "\\ No newline at end of file\n";
            return;
        }
        text.remove_prefix(end + 1);
    }
}

std::pair<std::size_t, std::size_t> affected_span(std::string_view original, std::size_t pos,
                                                  std::string_view old_text, std::string_view new_text) {
    const auto preceding = pos ? original.rfind('\n', pos - 1) : original.npos;
    const auto start = preceding == original.npos ? 0 : preceding + 1;
    auto end = pos + old_text.size();
    const bool whole_deletion = new_text.empty() && start == pos && old_text.ends_with('\n');
    if (!whole_deletion && (!old_text.ends_with('\n') || !new_text.ends_with('\n'))) {
        const auto next = original.find('\n', end);
        end = next == original.npos ? original.size() : next + 1;
    }
    return {start, end};
}

// Verify every existing parent component is a real directory (not a symlink or file).
// 校验所有已存在的父目录分量都是真实目录（而非符号链接或普通文件）。
bool parent_exists_and_safe(const fs::path& root, const fs::path& relative) {
    fs::path current = root;
    bool all_exist = true;
    for (const auto& part : relative.parent_path()) {
        if (part.empty() || part == ".") continue;
        current /= part;
        std::error_code ec;
        const auto status = fs::symlink_status(current, ec);
        if (ec || status.type() == fs::file_type::not_found) {
            all_exist = false;
            continue;
        }
        if (fs::is_symlink(status))
            throw std::runtime_error("Symbolic links are not allowed");
        if (!fs::is_directory(status))
            throw std::runtime_error("Parent path is not a directory");
    }
    return all_exist;
}

void remove_empty_dirs(const std::vector<fs::path>& created) noexcept {
    for (auto it = created.rbegin(); it != created.rend(); ++it) {
        std::error_code ec;
        fs::remove(*it, ec);
    }
}

// Create missing parent directories component-by-component after approval without following symlinks.
// 审批通过后逐级创建缺失的父目录，全程禁止跟随符号链接。
std::vector<fs::path> create_missing_parents(const fs::path& root, const fs::path& relative,
                                             const std::function<bool()>& cancelled) {
    std::vector<fs::path> created;
    fs::path current = root;
    try {
        for (const auto& part : relative.parent_path()) {
            check_cancelled(cancelled);
            if (part.empty() || part == ".") continue;
            if (part == ".." || part.has_root_path())
                throw std::runtime_error("Parent and hidden paths are not allowed");
            if (part.native().front() == '.' &&
                !workspace_detail::allowed_dot_component(workspace_detail::utf8(part), false))
                throw std::runtime_error("Parent and hidden paths are not allowed");
            current /= part;
            const auto status = fs::symlink_status(current);
            if (status.type() == fs::file_type::not_found) {
                fs::create_directory(current);
                created.push_back(current);
            } else if (fs::is_symlink(status)) {
                throw std::runtime_error("Symbolic links are not allowed");
            } else if (!fs::is_directory(status)) {
                throw std::runtime_error("Parent path is not a directory");
            }
        }
    } catch (...) {
        remove_empty_dirs(created);
        throw;
    }
    return created;
}

} // namespace（匿名命名空间）

EditPlan plan_edit(const EditRequest& request, std::string_view original) {
    const bool create = !request.old_text;
    if (create) {
        if (request.new_text.size() > max_create_fragment)
            throw std::runtime_error("Use create_file with at most 256 KiB.");
    } else if (request.new_text.size() > max_fragment || request.old_text->size() > max_fragment) {
        throw std::runtime_error("Use an edit of at most 64 KiB per fragment.");
    }
    if (create && !original.empty()) throw std::runtime_error("File already exists");
    if (!is_text(request.path) || request.path.find_first_of("\t\r\n") != request.path.npos ||
        !is_text(original) || !is_text(request.new_text) || !is_text(request.old_text.value_or("")))
        throw std::runtime_error("Edits require a visible path and UTF-8 text.");
    const auto source = original.empty() ? request.new_text : original;
    const bool crlf = validate_line_endings(source);
    const auto old_text = line_endings(request.old_text.value_or(""), crlf);
    const auto new_text = line_endings(request.new_text, crlf);
    if (!create && old_text == new_text) throw std::runtime_error("Edit would make no change");
    if (request.replace_all) {
        if (create || old_text.empty())
            throw std::runtime_error("replace_all requires nonempty old_text on an existing file.");
        std::vector<std::size_t> positions;
        for (std::size_t pos = original.find(old_text); pos != original.npos;
             pos = original.find(old_text, pos + old_text.size())) {
            positions.push_back(pos);
            if (positions.size() > max_replacements)
                throw std::runtime_error("Too many matches for replace_all (maximum 500).");
        }
        if (positions.empty()) throw std::runtime_error("Text not found. Read the current file first.");

        struct Span {
            std::size_t start;
            std::size_t end;
            std::vector<std::size_t> matches;
        };
        std::vector<Span> spans;
        for (const auto pos : positions) {
            const auto [start, end] = affected_span(original, pos, old_text, new_text);
            if (!spans.empty() && start <= spans.back().end) {
                spans.back().end = std::max(spans.back().end, end);
                spans.back().matches.push_back(pos);
            } else {
                spans.push_back({start, end, {pos}});
            }
        }

        if (unsafe_display(request.path))
            throw std::runtime_error("Control characters prevent a reliable preview.");

        EditPlan plan;
        plan.replacements = positions.size();
        plan.preview = "--- a/" + request.path + "\n+++ b/" + request.path + "\n";
        std::size_t total_before = 0;
        std::size_t total_after = 0;
        std::size_t total_lines_before = 0;
        std::size_t total_lines_after = 0;
        std::size_t cursor = 0;
        std::ptrdiff_t line_delta = 0;

        for (const auto& span : spans) {
            plan.contents.append(original.substr(cursor, span.start - cursor));
            const auto before = original.substr(span.start, span.end - span.start);
            std::string after;
            std::size_t local = span.start;
            for (const auto pos : span.matches) {
                after.append(original.substr(local, pos - local));
                after.append(new_text);
                local = pos + old_text.size();
            }
            after.append(original.substr(local, span.end - local));

            total_before += before.size();
            total_after += after.size();
            const auto lb = line_count(before);
            const auto la = line_count(after);
            total_lines_before += lb;
            total_lines_after += la;
            if (total_before > max_fragment || total_after > max_fragment)
                throw std::runtime_error("Preview too large. Request a smaller change.");
            if (total_lines_before > max_preview_lines || total_lines_after > max_preview_lines)
                throw std::runtime_error("Preview exceeds 800 lines. Request a smaller change.");
            if (unsafe_display(before) || unsafe_display(after))
                throw std::runtime_error("Control characters prevent a reliable preview.");

            const auto old_line = 1 + line_count(original.substr(0, span.start));
            const auto new_line = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(old_line) + line_delta);
            plan.preview += "@@ -" + std::to_string(lb ? old_line : old_line - 1) +
                            "," + std::to_string(lb) +
                            " +" + std::to_string(la ? new_line : new_line - 1) +
                            "," + std::to_string(la) + (crlf ? " @@ CRLF\n" : " @@\n");
            append_lines(plan.preview, before, '-');
            append_lines(plan.preview, after, '+');
            plan.contents.append(after);
            cursor = span.end;
            line_delta += static_cast<std::ptrdiff_t>(la) - static_cast<std::ptrdiff_t>(lb);
        }
        plan.contents.append(original.substr(cursor));
        return plan;
    }

    const auto [pos, match_len, replacement] = match_edit(original, old_text, new_text);

    // Preview whole affected lines, including unchanged text on either side of the match.
    // 预览完整受影响行，保留匹配文本两侧未改动的内容。
    const auto matched_old = original.substr(pos, match_len);
    const auto [start, end] = affected_span(original, pos, matched_old, replacement);
    const auto before = original.substr(start, end - start);
    const auto after_size = before.size() - match_len + replacement.size();
    if (!create && (before.size() > max_fragment || after_size > max_fragment))
        throw std::runtime_error("Preview too large. Request a smaller change.");

    EditPlan plan;
    plan.contents = original;
    plan.contents.replace(pos, match_len, replacement);
    const auto after = std::string_view(plan.contents).substr(start, after_size);
    const auto line = 1 + line_count(original.substr(0, start));
    const auto lines_before = line_count(before);
    const auto lines_after = line_count(after);
    if (create) {
        if (lines_after > max_create_lines)
            throw std::runtime_error("New file exceeds 4000 lines.");
    } else if (lines_before > max_preview_lines || lines_after > max_preview_lines) {
        throw std::runtime_error("Preview exceeds 800 lines. Request a smaller change.");
    }
    if (unsafe_display(request.path) || unsafe_display(before) || unsafe_display(after))
        throw std::runtime_error("Control characters prevent a reliable preview.");
    plan.preview = "--- " + (create ? std::string("/dev/null") : "a/" + request.path) +
                   "\n+++ b/" + request.path + "\n@@ -" + std::to_string(lines_before ? line : line - 1) +
                   "," + std::to_string(lines_before) + " +" + std::to_string(lines_after ? line : line - 1) +
                   "," + std::to_string(lines_after) + (crlf ? " @@ CRLF\n" : " @@\n");
    append_lines(plan.preview, before, '-');
    append_lines(plan.preview, after, '+', create ? max_create_preview_lines : std::string_view::npos);
    return plan;
}

EditPlan plan_multi_edit(const MultiEditRequest& request, std::string_view original) {
    constexpr std::size_t max_hunks = 32;
    if (request.edits.empty() || request.edits.size() > max_hunks)
        throw std::runtime_error("Expected between 1 and 32 edits.");
    if (!is_text(request.path) || request.path.find_first_of("\t\r\n") != request.path.npos ||
        unsafe_display(request.path) || !is_text(original))
        throw std::runtime_error("Edits require a visible path and UTF-8 text.");
    const bool crlf = validate_line_endings(original);

    std::string current(original);
    std::size_t total_replacements = 0;
    for (std::size_t i = 0; i < request.edits.size(); ++i) {
        const auto& hunk = request.edits[i];
        const auto idx = std::to_string(i + 1);
        if (hunk.old_text.size() > max_fragment || hunk.new_text.size() > max_fragment)
            throw std::runtime_error("Edit hunk " + idx + " exceeds 64 KiB per fragment.");
        if (!is_text(hunk.old_text) || !is_text(hunk.new_text))
            throw std::runtime_error("Edit hunk " + idx + " requires UTF-8 text.");
        if (hunk.old_text.empty())
            throw std::runtime_error("Edit hunk " + idx + " requires nonempty old_text.");
        const auto old_text = line_endings(hunk.old_text, crlf);
        const auto new_text = line_endings(hunk.new_text, crlf);
        if (old_text == new_text)
            throw std::runtime_error("Edit hunk " + idx + " would make no change.");

        if (hunk.replace_all) {
            std::string rebuilt;
            std::size_t cursor = 0;
            std::size_t matches = 0;
            for (auto pos = current.find(old_text); pos != current.npos;
                 pos = current.find(old_text, pos + old_text.size())) {
                ++matches;
                if (total_replacements + matches > max_replacements)
                    throw std::runtime_error("Too many replacements across edits (maximum 500).");
                rebuilt.append(current, cursor, pos - cursor);
                rebuilt.append(new_text);
                cursor = pos + old_text.size();
            }
            if (!matches)
                throw std::runtime_error("Text not found in edit hunk " + idx + ". Read the current file first.");
            rebuilt.append(current, cursor);
            current = std::move(rebuilt);
            total_replacements += matches;
        } else {
            const auto [pos, match_len, replacement] =
                match_edit(current, old_text, new_text, " in hunk " + idx);
            if (total_replacements + 1 > max_replacements)
                throw std::runtime_error("Too many replacements across edits (maximum 500).");
            current.replace(pos, match_len, replacement);
            ++total_replacements;
        }
    }
    if (current == original) throw std::runtime_error("Edits would make no net change.");

    EditPlan plan;
    plan.preview = checkpoint_diff(request.path, false, original, current);
    if (plan.preview.empty() || plan.preview.find("[diff hidden:") != plan.preview.npos ||
        plan.preview.find("[diff truncated]") != plan.preview.npos ||
        plan.preview.find("[invalid diff path]") != plan.preview.npos)
        throw std::runtime_error("Preview too large or contains unsupported control characters.");
    if (count_changed_lines(plan.preview) > max_changed_lines)
        throw std::runtime_error("Preview exceeds 1200 changed lines. Request a smaller change.");
    plan.contents = std::move(current);
    plan.replacements = total_replacements;
    return plan;
}

std::string Workspace::apply_edits(const MultiEditRequest& request, const ApproveEdit& approve,
                                   const std::function<bool()>& cancelled) const {
    if (!approve) throw std::runtime_error("Editing requires approval.");
    validate_edit_path(request.path);
    const auto path = resolve(request.path, cancelled).lexically_relative(root_path());
    auto snapshot = edit_file::read(root_path(), path, false);
    if (!workspace_detail::valid_file_text(snapshot.bytes, cancelled)) throw std::runtime_error("Expected UTF-8 text");
    // Reject edits when the file changed on disk after the model last read it.
    // 若文件在上次读取后已在磁盘上被修改，拒绝直接覆盖编辑。
    if (const auto expected = last_read_hash(path); expected && fnv1a_64(snapshot.bytes) != *expected)
        throw std::runtime_error("File changed on disk since it was last read. Read the file again before editing.");
    auto plan = plan_multi_edit(request, snapshot.bytes);
    if (plan.contents.size() > workspace_detail::max_file) throw std::runtime_error("Edited file exceeds 4 MiB");
    const auto next_hash = fnv1a_64(plan.contents);
    const auto replacements = plan.replacements;
    const auto confirm = [&] {
        check_cancelled(cancelled);
        const auto relative = workspace_detail::utf8(path);
        const bool accepted = approve({relative, plan.preview, false});
        check_cancelled(cancelled);
        if (!accepted) throw std::runtime_error("User declined this change. Do not retry it.");
    };
    bool synced;
    if (const auto history = active_history()) {
        synced = history->commit(path, false, std::move(snapshot), std::move(plan.contents), confirm, cancelled);
    } else {
        confirm();
        synced = edit_file::synced(edit_file::commit(root_path(), path, snapshot, plan.contents, cancelled));
    }
    record_read_hash(path, next_hash);
    if (!synced) throw PublicationUncertain{};
    return "Applied " + std::to_string(replacements) +
           (replacements == 1 ? " replacement across " : " replacements across ") +
           std::to_string(request.edits.size()) +
           (request.edits.size() == 1 ? " edit." : " edits.");
}

std::string Workspace::apply(const EditRequest& request, const ApproveEdit& approve,
                             const std::function<bool()>& cancelled) const {
    if (!approve) throw std::runtime_error("Editing requires approval.");
    validate_edit_path(request.path);
    const auto path = resolve(request.path, cancelled).lexically_relative(root_path());
    if (!is_text(request.new_text) || (request.old_text && !is_text(*request.old_text)))
        throw std::runtime_error("Edits require UTF-8 text");
    const bool create = !request.old_text;

    if (create && request.create_parents && !parent_exists_and_safe(root_path(), path)) {
        auto plan = plan_edit(request, "");
        if (plan.contents.size() > workspace_detail::max_file) throw std::runtime_error("Edited file exceeds 4 MiB");
        const auto history = active_history();
        if (history) history->check_new_edit(path, plan.contents.size());
        const auto next_hash = fnv1a_64(plan.contents);
        check_cancelled(cancelled);
        const auto relative = workspace_detail::utf8(path);
        const bool accepted = approve({relative, plan.preview, true});
        check_cancelled(cancelled);
        if (!accepted) throw std::runtime_error("User declined this change. Do not retry it.");

        const auto created_dirs = create_missing_parents(root_path(), path, cancelled);
        bool synced = false;
        try {
            auto snapshot = edit_file::read(root_path(), path, true);
            if (history) {
                synced = history->commit(path, true, std::move(snapshot), std::move(plan.contents), [] {}, cancelled);
            } else {
                synced = edit_file::synced(edit_file::commit(root_path(), path, snapshot, plan.contents, cancelled));
            }
        } catch (...) {
            remove_empty_dirs(created_dirs);
            throw;
        }
        record_read_hash(path, next_hash);
        if (!synced) throw PublicationUncertain{};
        return "Created file.";
    }

    auto snapshot = edit_file::read(root_path(), path, create);
    if (!workspace_detail::valid_file_text(snapshot.bytes, cancelled)) throw std::runtime_error("Expected UTF-8 text");
    // Reject edits when the file changed on disk after the model last read it.
    // 若文件在上次读取后已在磁盘上被修改，拒绝直接覆盖编辑。
    if (!create) {
        if (const auto expected = last_read_hash(path); expected && fnv1a_64(snapshot.bytes) != *expected)
            throw std::runtime_error("File changed on disk since it was last read. Read the file again before editing.");
    }
    auto plan = plan_edit(request, snapshot.bytes);
    if (plan.contents.size() > workspace_detail::max_file) throw std::runtime_error("Edited file exceeds 4 MiB");
    const auto next_hash = fnv1a_64(plan.contents);
    const auto replacements = plan.replacements;
    const auto confirm = [&] {
        check_cancelled(cancelled);
        const auto relative = workspace_detail::utf8(path);
        const bool accepted = approve({relative, plan.preview, create});
        check_cancelled(cancelled);
        if (!accepted) throw std::runtime_error("User declined this change. Do not retry it.");
    };
    bool synced;
    if (const auto history = active_history()) {
        synced = history->commit(path, create, std::move(snapshot), std::move(plan.contents), confirm, cancelled);
    } else {
        confirm();
        synced = edit_file::synced(edit_file::commit(root_path(), path, snapshot, plan.contents, cancelled));
    }
    record_read_hash(path, next_hash);
    if (!synced) throw PublicationUncertain{};
    if (create) return "Created file.";
    return replacements == 1 ? "Applied exactly one replacement."
                             : "Applied " + std::to_string(replacements) + " replacements.";
}

std::string Workspace::delete_file(const std::string& relative, const ApproveEdit& approve,
                                   const std::function<bool()>& cancelled) const {
    if (!approve) throw std::runtime_error("Deleting requires approval.");
    validate_edit_path(relative);
    if (!is_text(relative) || unsafe_display(relative))
        throw std::runtime_error("Invalid delete path");
    const auto path = resolve(relative, cancelled).lexically_relative(root_path());
    auto snapshot = edit_file::read(root_path(), path, false);
    if (const auto expected = last_read_hash(path); expected && fnv1a_64(snapshot.bytes) != *expected)
        throw std::runtime_error("File changed on disk since it was last read. Read the file again before deleting.");
    const auto rel = workspace_detail::utf8(path);
    std::string preview;
    if (workspace_detail::valid_file_text(snapshot.bytes, cancelled)) {
        preview = checkpoint_diff(rel, false, snapshot.bytes, "");
    }
    if (preview.empty() || preview.find("[diff hidden:") != preview.npos ||
        preview.find("[diff truncated]") != preview.npos ||
        preview.find("[invalid diff path]") != preview.npos) {
        preview = "--- a/" + rel + "\n+++ /dev/null\n[delete " + std::to_string(snapshot.bytes.size()) + " bytes]\n";
    }
    check_cancelled(cancelled);
    const bool accepted = approve({rel, preview, false});
    check_cancelled(cancelled);
    if (!accepted) throw std::runtime_error("User declined this deletion. Do not retry it.");
    const bool synced = edit_file::remove_created(root_path(), path, snapshot, cancelled);
    forget_read_hash(path);
    if (!synced) throw PublicationUncertain{};
    return "Deleted " + rel + " (not tracked in file undo checkpoints).";
}

std::string Workspace::move_file(const std::string& from_relative, const std::string& to_relative,
                                 const ApproveEdit& approve, const std::function<bool()>& cancelled,
                                 bool create_parents) const {
    if (!approve) throw std::runtime_error("Moving requires approval.");
    validate_edit_path(from_relative);
    validate_edit_path(to_relative);
    if (!is_text(from_relative) || unsafe_display(from_relative) ||
        !is_text(to_relative) || unsafe_display(to_relative))
        throw std::runtime_error("Invalid move path");
    const auto from_path = resolve(from_relative, cancelled).lexically_relative(root_path());
    const auto to_path = resolve(to_relative, cancelled).lexically_relative(root_path());
    if (from_path == to_path)
        throw std::runtime_error("Source and destination paths are identical.");
    auto src_snapshot = edit_file::read(root_path(), from_path, false);
    if (const auto expected = last_read_hash(from_path); expected && fnv1a_64(src_snapshot.bytes) != *expected)
        throw std::runtime_error("File changed on disk since it was last read. Read the file again before moving.");
    const bool dst_parent_exists = parent_exists_and_safe(root_path(), to_path);
    if (!dst_parent_exists && !create_parents)
        throw std::runtime_error("Destination parent directory does not exist.");
    edit_file::Snapshot dst_snapshot;
    if (dst_parent_exists) {
        dst_snapshot = edit_file::read(root_path(), to_path, true);
    }
    const auto from_rel = workspace_detail::utf8(from_path);
    const auto to_rel = workspace_detail::utf8(to_path);
    const auto preview = "--- a/" + from_rel + "\n+++ b/" + to_rel + "\n[move " +
                         std::to_string(src_snapshot.bytes.size()) + " bytes]\n";
    check_cancelled(cancelled);
    const bool accepted = approve({to_rel, preview, false, from_rel});
    check_cancelled(cancelled);
    if (!accepted) throw std::runtime_error("User declined this move. Do not retry it.");

    std::vector<fs::path> created_dirs;
    std::shared_ptr<const edit_file::Identity> dst_id;
    const auto next_hash = fnv1a_64(src_snapshot.bytes);
    const auto source_mode = edit_file::file_mode(src_snapshot);
    try {
        if (!dst_parent_exists) {
            created_dirs = create_missing_parents(root_path(), to_path, cancelled);
            dst_snapshot = edit_file::read(root_path(), to_path, true);
        }
        dst_id = edit_file::commit(root_path(), to_path, dst_snapshot, src_snapshot.bytes, cancelled, {}, source_mode);
    } catch (...) {
        remove_empty_dirs(created_dirs);
        throw;
    }
    if (!dst_id) throw PublicationUncertain{};
    bool src_synced = false;
    try {
        src_synced = edit_file::remove_created(root_path(), from_path, src_snapshot, cancelled);
    } catch (const std::exception& error) {
        record_read_hash(to_path, next_hash);
        throw std::runtime_error("Created " + to_rel + " but could not remove " + from_rel + ": " + error.what());
    }
    forget_read_hash(from_path);
    record_read_hash(to_path, next_hash);
    if (!edit_file::synced(dst_id) || !src_synced) throw PublicationUncertain{};
    return "Moved " + from_rel + " to " + to_rel + " (not tracked in file undo checkpoints).";
}

} // namespace mint（命名空间结束）
