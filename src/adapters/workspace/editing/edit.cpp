#include "workspace/workspace.h"
#include "checkpoint_diff.h"
#include "edit_history.h"
#include "files/paths.h"
#include "files/text_file.h"
#include "core/cancellation.h"
#include "core/hash.h"
#include "core/text.h"

#include <algorithm>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint {
namespace {

constexpr std::size_t max_fragment = 16 * 1024;
constexpr std::size_t max_replacements = 500;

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

void append_lines(std::string& diff, std::string_view text, char marker) {
    while (!text.empty()) {
        const auto end = text.find('\n');
        diff += marker;
        diff += text.substr(0, end);
        diff += '\n';
        if (end == text.npos) {
            diff += "\\ No newline at end of file\n";
            break;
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

} // namespace（匿名命名空间）

EditPlan plan_edit(const EditRequest& request, std::string_view original) {
    const bool create = !request.old_text;
    if (request.new_text.size() > max_fragment || request.old_text.value_or("").size() > max_fragment)
        throw std::runtime_error("Use an edit of at most 16 KiB per fragment.");
    if (create && !original.empty()) throw std::runtime_error("File already exists");
    if (!is_text(request.path) || request.path.find_first_of("\t\r\n") != request.path.npos ||
        !is_text(original) || !is_text(request.new_text) || !is_text(request.old_text.value_or("")))
        throw std::runtime_error("Edits require a visible path and UTF-8 text.");
    const auto source = original.empty() ? request.new_text : original;
    const bool crlf = source.find('\r') != source.npos;
    if (crlf) {
        for (std::size_t i = 0; i < source.size(); ++i) {
            if ((source[i] == '\r' && !source.substr(i).starts_with("\r\n")) ||
                (source[i] == '\n' && (!i || source[i - 1] != '\r')))
                throw std::runtime_error("Mixed or unsupported line endings");
        }
    }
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
            if (total_lines_before > 200 || total_lines_after > 200)
                throw std::runtime_error("Preview exceeds 200 lines. Request a smaller change.");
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

    const auto pos = original.find(old_text);
    if (pos == original.npos) throw std::runtime_error("Text not found. Read the current file first.");
    if (!original.empty() && original.find(old_text, pos + 1) != original.npos)
        throw std::runtime_error("Ambiguous edit. Include more surrounding text.");

    // Preview whole affected lines, including unchanged text on either side of the match.
    // 预览完整受影响行，保留匹配文本两侧未改动的内容。
    const auto [start, end] = affected_span(original, pos, old_text, new_text);
    const auto before = original.substr(start, end - start);
    const auto after_size = before.size() - old_text.size() + new_text.size();
    if (before.size() > max_fragment || after_size > max_fragment)
        throw std::runtime_error("Preview too large. Request a smaller change.");

    EditPlan plan;
    plan.contents = original;
    plan.contents.replace(pos, old_text.size(), new_text);
    const auto after = std::string_view(plan.contents).substr(start, after_size);
    const auto line = 1 + line_count(original.substr(0, start));
    const auto lines_before = line_count(before);
    const auto lines_after = line_count(after);
    if (lines_before > 200 || lines_after > 200)
        throw std::runtime_error("Preview exceeds 200 lines. Request a smaller change.");
    if (unsafe_display(request.path) || unsafe_display(before) || unsafe_display(after))
        throw std::runtime_error("Control characters prevent a reliable preview.");
    plan.preview = "--- " + (create ? std::string("/dev/null") : "a/" + request.path) +
                   "\n+++ b/" + request.path + "\n@@ -" + std::to_string(lines_before ? line : line - 1) +
                   "," + std::to_string(lines_before) + " +" + std::to_string(lines_after ? line : line - 1) +
                   "," + std::to_string(lines_after) + (crlf ? " @@ CRLF\n" : " @@\n");
    append_lines(plan.preview, before, '-');
    append_lines(plan.preview, after, '+');
    return plan;
}

EditPlan plan_multi_edit(const MultiEditRequest& request, std::string_view original) {
    constexpr std::size_t max_hunks = 32;
    constexpr std::size_t max_changed_lines = 400;
    if (request.edits.empty() || request.edits.size() > max_hunks)
        throw std::runtime_error("Expected between 1 and 32 edits.");
    if (!is_text(request.path) || request.path.find_first_of("\t\r\n") != request.path.npos ||
        unsafe_display(request.path) || !is_text(original))
        throw std::runtime_error("Edits require a visible path and UTF-8 text.");
    const bool crlf = original.find('\r') != original.npos;
    if (crlf) {
        for (std::size_t i = 0; i < original.size(); ++i) {
            if ((original[i] == '\r' && !original.substr(i).starts_with("\r\n")) ||
                (original[i] == '\n' && (!i || original[i - 1] != '\r')))
                throw std::runtime_error("Mixed or unsupported line endings");
        }
    }

    std::string current(original);
    std::size_t total_replacements = 0;
    for (std::size_t i = 0; i < request.edits.size(); ++i) {
        const auto& hunk = request.edits[i];
        const auto idx = std::to_string(i + 1);
        if (hunk.old_text.size() > max_fragment || hunk.new_text.size() > max_fragment)
            throw std::runtime_error("Edit hunk " + idx + " exceeds 16 KiB per fragment.");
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
            const auto pos = current.find(old_text);
            if (pos == current.npos)
                throw std::runtime_error("Text not found in edit hunk " + idx + ". Read the current file first.");
            if (current.find(old_text, pos + 1) != current.npos)
                throw std::runtime_error("Ambiguous match in edit hunk " + idx + ". Include more surrounding text.");
            if (total_replacements + 1 > max_replacements)
                throw std::runtime_error("Too many replacements across edits (maximum 500).");
            current.replace(pos, old_text.size(), new_text);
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
    std::size_t changed_lines = 0;
    std::size_t pos = 0;
    while (pos < plan.preview.size()) {
        const auto nl = plan.preview.find('\n', pos);
        const auto line = std::string_view(plan.preview).substr(pos, nl == plan.preview.npos ? plan.preview.size() - pos : nl - pos);
        if ((line.starts_with('+') && !line.starts_with("+++ ")) ||
            (line.starts_with('-') && !line.starts_with("--- "))) {
            ++changed_lines;
        }
        if (nl == plan.preview.npos) break;
        pos = nl + 1;
    }
    if (changed_lines > max_changed_lines)
        throw std::runtime_error("Preview exceeds 400 changed lines. Request a smaller change.");
    plan.contents = std::move(current);
    plan.replacements = total_replacements;
    return plan;
}

std::string Workspace::apply_edits(const MultiEditRequest& request, const ApproveEdit& approve,
                                   const std::function<bool()>& cancelled) const {
    if (!approve) throw std::runtime_error("Editing requires approval.");
    const auto& name = request.path;
    if (name.size() > 1024 || name.find('\t') != name.npos || name.ends_with('/') || name.ends_with("/."))
        throw std::runtime_error("Invalid edit path");
    const auto path = resolve(name, cancelled).lexically_relative(root_path());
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
    if (!synced) return "File changed, but publication could not be verified or synced. Do not retry.";
    return "Applied " + std::to_string(replacements) +
           (replacements == 1 ? " replacement across " : " replacements across ") +
           std::to_string(request.edits.size()) +
           (request.edits.size() == 1 ? " edit." : " edits.");
}

std::string Workspace::apply(const EditRequest& request, const ApproveEdit& approve,
                             const std::function<bool()>& cancelled) const {
    if (!approve) throw std::runtime_error("Editing requires approval.");
    const auto& name = request.path;
    if (name.size() > 1024 || name.find('\t') != name.npos || name.ends_with('/') || name.ends_with("/."))
        throw std::runtime_error("Invalid edit path");
    const auto path = resolve(name, cancelled).lexically_relative(root_path());
    if (!is_text(request.new_text) || (request.old_text && !is_text(*request.old_text)))
        throw std::runtime_error("Edits require UTF-8 text");
    const bool create = !request.old_text;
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
    if (!synced) return "File changed, but publication could not be verified or synced. Do not retry.";
    if (create) return "Created file.";
    return replacements == 1 ? "Applied exactly one replacement."
                             : "Applied " + std::to_string(replacements) + " replacements.";
}

} // namespace mint（命名空间结束）
