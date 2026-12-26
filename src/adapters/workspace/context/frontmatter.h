#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mint::workspace_context {

struct MarkdownFileLabels {
    std::string_view dir_label;
    std::string_view missing_label;
    std::string_view file_subject;
    std::string_view file_open_subject;
    std::size_t max_bytes = 16384;
};

struct ParsedMarkdown {
    std::vector<std::pair<std::string, std::string>> fields;
    std::string body;
};

// Trim leading and trailing horizontal whitespace (spaces, tabs, carriage returns).
// 去除首尾水平空白字符（空格、制表符和回车）。
std::string_view trim_inline(std::string_view text) noexcept;

// Trim leading and trailing whitespace including newlines.
// 去除首尾空白字符（含换行符）。
std::string_view trim_block(std::string_view text) noexcept;

// Strip matching single or double quotes around an inline YAML scalar.
// 去除行内 YAML 标量首尾成对的单引号或双引号。
std::string unquote_scalar(std::string_view text);

// Sanitize text onto a single line and truncate cleanly at a UTF-8 boundary.
// 将文本清洗为单行并在 UTF-8 边界安全截断。
std::string single_line_summary(std::string_view raw, std::size_t max_bytes);

// Check that path exists as a real directory and is not a symbolic link.
// 检查路径是否为真实存在的目录且不是符号链接。
bool is_real_directory(const std::filesystem::path& path);

// Read a regular, non-symlink UTF-8 Markdown file with BOM stripping and size bounds.
// 读取普通非符号链接的 UTF-8 Markdown 文件，去除 BOM 并校验大小上限。
std::string read_checked_markdown(const std::filesystem::path& container,
                                  const std::filesystem::path& file,
                                  const MarkdownFileLabels& labels,
                                  const std::string& name,
                                  bool strict);

// Normalize CRLF and split optional leading YAML frontmatter key/value pairs from the body.
// 规范化换行符，并将可选的开头 YAML frontmatter 键值与正文分离。
ParsedMarkdown split_frontmatter(const std::string& raw);

// Agent profiles and slash commands share precedence, file checks and deterministic discovery.
// 代理配置与斜杠命令共用查找顺序、文件校验与稳定的发现规则。
struct MarkdownRoot {
    std::filesystem::path path;
    std::string source;
    bool available(bool strict) const;
};

std::vector<MarkdownRoot> markdown_roots(const std::filesystem::path& workspace, std::string_view folder);
std::vector<std::string> markdown_names(const std::filesystem::path& path);

template<class Item, class Parse>
std::vector<Item> discover_markdown(const std::filesystem::path& workspace, std::string_view folder,
                                    const MarkdownFileLabels& labels, std::size_t limit, Parse parse) {
    std::map<std::string, Item> found;
    for (const auto& root : markdown_roots(workspace, folder)) {
        if (found.size() >= limit) break;
        if (!root.available(false)) continue;
        for (const auto& name : markdown_names(root.path)) {
            if (found.size() >= limit) break;
            if (found.contains(name)) continue;
            const auto raw = read_checked_markdown(root.path, root.path / (name + ".md"), labels, name, false);
            if (raw.empty()) continue;
            try {
                found.emplace(name, parse(name, root.source, raw));
            } catch (const std::runtime_error&) {
                // Discovery skips malformed documents. Explicit loading reports the cause.
                // 发现阶段跳过格式错误的文档，显式加载时报告具体错误。
            }
        }
    }
    std::vector<Item> items;
    items.reserve(found.size());
    for (auto& [_, item] : found) items.push_back(std::move(item));
    return items;
}

struct NamedMarkdown {
    std::string source;
    std::string content;
};

std::optional<NamedMarkdown> find_markdown(const std::filesystem::path& workspace, std::string_view folder,
                                           const MarkdownFileLabels& labels, const std::string& name);

} // namespace mint::workspace_context（命名空间结束）
