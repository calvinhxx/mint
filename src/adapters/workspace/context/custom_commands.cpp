#include "workspace/custom_commands.h"
#include "frontmatter.h"
#include "core/text.h"

#include <stdexcept>
#include <utility>

namespace mint {
namespace {

namespace fs = std::filesystem;
namespace ctx = workspace_context;

constexpr std::size_t max_description_bytes = 160;
constexpr std::size_t max_hint_bytes = 80;
constexpr ctx::MarkdownFileLabels command_labels{
    .dir_label = "Commands",
    .missing_label = "Custom command",
    .file_subject = "Custom command",
    .file_open_subject = "custom command",
    .max_bytes = max_custom_command_bytes,
};

CustomCommandDocument parse_command_document(const std::string& name, const std::string& source,
                                             const std::string& raw) {
    CustomCommandDocument doc;
    doc.info.name = name;
    doc.info.source = source;
    doc.info.bytes = raw.size();

    auto parsed = ctx::split_frontmatter(raw);
    for (const auto& [key, raw_val] : parsed.fields) {
        const auto val = ctx::unquote_scalar(raw_val);
        if (val.empty()) continue;
        if (key == "description") {
            doc.info.description = ctx::single_line_summary(val, max_description_bytes);
        } else if (key == "argument_hint" || key == "argument-hint") {
            doc.info.argument_hint = ctx::single_line_summary(val, max_hint_bytes);
        }
    }
    doc.body = std::string(ctx::trim_block(parsed.body));
    if (doc.body.empty())
        throw std::runtime_error("Custom command body is empty: " + name);
    return doc;
}

} // namespace（匿名命名空间）

bool valid_custom_command_name(std::string_view name) noexcept {
    return valid_identifier(name);
}

std::vector<CustomCommandInfo> discover_custom_commands(const fs::path& workspace_root) {
    return ctx::discover_markdown<CustomCommandInfo>(
        workspace_root, "commands", command_labels, max_custom_commands,
        [](const auto& name, const auto& source, const auto& raw) {
            return parse_command_document(name, source, raw).info;
        });
}

std::optional<CustomCommandDocument> try_load_custom_command(const fs::path& workspace_root,
                                                             std::string_view name_view) {
    const std::string name(name_view);
    if (const auto doc = ctx::find_markdown(workspace_root, "commands", command_labels, name))
        return parse_command_document(name, doc->source, doc->content);
    return std::nullopt;
}

CustomCommandDocument load_custom_command(const fs::path& workspace_root, std::string_view name) {
    if (!valid_custom_command_name(name))
        throw std::runtime_error("Invalid custom command name.");
    if (auto doc = try_load_custom_command(workspace_root, name)) return std::move(*doc);
    throw std::runtime_error("Custom command not found: " + std::string(name));
}

std::string expand_custom_command(const CustomCommandDocument& command, std::string_view arguments) {
    constexpr std::string_view placeholder = "$ARGUMENTS";
    constexpr std::size_t max_prompt_bytes = 1024 * 1024;
    std::string out;
    const auto append = [&](std::string_view part) {
        if (part.size() > max_prompt_bytes - out.size())
            throw std::runtime_error("Expanded custom command exceeds 1 MiB.");
        out.append(part);
    };
    std::string_view rest = command.body;
    bool replaced = false;
    for (auto hit = rest.find(placeholder); hit != rest.npos; hit = rest.find(placeholder)) {
        append(rest.substr(0, hit));
        append(arguments);
        replaced = true;
        rest.remove_prefix(hit + placeholder.size());
    }
    append(rest);
    if (!replaced && !arguments.empty()) {
        append("\n\nArguments: ");
        append(arguments);
    }
    return out;
}

} // namespace mint（命名空间结束）
