#include "frontmatter.h"
#include "core/text.h"
#include "platform/paths.h"
#include "platform/publication.h"

#include <algorithm>

#include <stdexcept>

namespace mint::workspace_context {
namespace fs = std::filesystem;

std::string_view trim_inline(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
        text.remove_suffix(1);
    return text;
}

std::string_view trim_block(std::string_view text) noexcept {
    const auto is_space = [](char ch) noexcept {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    };
    while (!text.empty() && is_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && is_space(text.back())) text.remove_suffix(1);
    return text;
}

std::string unquote_scalar(std::string_view text) {
    text = trim_inline(text);
    if (text.size() >= 2 &&
        ((text.front() == '"' && text.back() == '"') || (text.front() == '\'' && text.back() == '\''))) {
        text = text.substr(1, text.size() - 2);
    }
    return std::string(text);
}

std::string single_line_summary(std::string_view raw, std::size_t max_bytes) {
    auto cleaned = clean_output(raw);
    for (char& ch : cleaned) {
        if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
    }
    return truncate_utf8(cleaned, max_bytes);
}

bool is_real_directory(const fs::path& path) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    return !ec && fs::exists(status) && !fs::is_symlink(status) && fs::is_directory(status);
}

std::string read_checked_markdown(const fs::path& container, const fs::path& file,
                                  const MarkdownFileLabels& labels, const std::string& name, bool strict) {
    if (!is_real_directory(container)) {
        if (strict) throw std::runtime_error(std::string(labels.dir_label) + " directory is missing or unsafe: " + name);
        return {};
    }
    // Check type and size on the opened handle, including Windows reparse points.
    // 通过打开的句柄核验文件类型和大小，同时拒绝 Windows 重解析点。
    auto file_data = platform::read_regular_file(file, labels.max_bytes);
    using platform::ReadFileStatus;
    if (file_data.status != ReadFileStatus::Ok || file_data.content.empty()) {
        if (!strict) return {};
        switch (file_data.status) {
        case ReadFileStatus::NotFound:
            throw std::runtime_error(std::string(labels.missing_label) + " not found: " + name);
        case ReadFileStatus::NotRegular:
            throw std::runtime_error(std::string(labels.file_subject) +
                                     " must be a regular file without symlinks: " + name);
        case ReadFileStatus::Failed:
            throw std::runtime_error("Cannot read " + std::string(labels.file_open_subject) + ": " + name);
        default:
            throw std::runtime_error(std::string(labels.file_subject) + " must be between 1 and " +
                                     std::to_string(labels.max_bytes) + " bytes: " + name);
        }
    }
    auto& content = file_data.content;
    if (content.starts_with("\xef\xbb\xbf")) content.erase(0, 3);
    if (!is_text(content) || unsafe_display(content)) {
        if (strict)
            throw std::runtime_error(std::string(labels.file_subject) + " must contain safe UTF-8 text: " + name);
        return {};
    }
    return std::move(content);
}

ParsedMarkdown split_frontmatter(const std::string& raw) {
    ParsedMarkdown out;
    std::string normalized;
    normalized.reserve(raw.size());
    for (const char ch : raw) {
        if (ch != '\r') normalized.push_back(ch);
    }

    std::string_view body = normalized;
    if (body.starts_with("---\n")) {
        auto lines = body.substr(4);
        while (!lines.empty()) {
            const auto nl = lines.find('\n');
            const auto line = lines.substr(0, nl);
            lines.remove_prefix(nl == lines.npos ? lines.size() : nl + 1);
            if (line == "---") {
                out.body = lines;
                return out;
            }
            if (const auto colon = line.find(':'); colon != line.npos) {
                const auto key = trim_inline(line.substr(0, colon));
                if (!key.empty()) out.fields.emplace_back(key, line.substr(colon + 1));
            }
        }
        out.fields.clear();
    }
    out.body.assign(body.begin(), body.end());
    return out;
}

std::vector<MarkdownRoot> markdown_roots(const fs::path& workspace, std::string_view folder) {
    std::vector<MarkdownRoot> roots;
    for (const char* name : {".mint", ".agents", ".claude"})
        roots.push_back({workspace / name / folder, "project"});
    if (const auto home = platform::mint_home(); home && home->is_absolute())
        roots.push_back({*home / folder, "user"});
    return roots;
}

bool MarkdownRoot::available(bool strict) const {
    const auto directory = [&](const fs::path& dir) {
        std::error_code ec;
        const auto status = fs::symlink_status(dir, ec);
        if (!ec && fs::is_symlink(status) && strict)
            throw std::runtime_error("Markdown directory must not be a symlink: " + dir.filename().string());
        return !ec && fs::is_directory(status);
    };
    return (source != "project" || directory(path.parent_path())) && directory(path);
}

std::vector<std::string> markdown_names(const fs::path& path) {
    std::vector<std::string> names;
    std::error_code ec;
    for (fs::directory_iterator it(path, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const auto file = it->path().filename();
        if (file.extension() != ".md") continue;
        const auto stem = file.stem().generic_u8string();
        std::string name(stem.begin(), stem.end());
        if (valid_identifier(name)) names.push_back(std::move(name));
    }
    std::ranges::sort(names);
    return names;
}

std::optional<NamedMarkdown> find_markdown(const fs::path& workspace, std::string_view folder,
                                           const MarkdownFileLabels& labels, const std::string& name) {
    if (!valid_identifier(name)) return std::nullopt;
    for (const auto& root : markdown_roots(workspace, folder)) {
        if (!root.available(true)) continue;
        const auto file = root.path / (name + ".md");
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(file, ec))) continue;
        return NamedMarkdown{root.source, read_checked_markdown(root.path, file, labels, name, true)};
    }
    return std::nullopt;
}

} // namespace mint::workspace_context（命名空间结束）
