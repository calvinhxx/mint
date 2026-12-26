#include "workspace/agents.h"
#include "frontmatter.h"
#include "core/text.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mint {
namespace {

namespace fs = std::filesystem;
namespace ctx = workspace_context;

constexpr std::size_t max_description_bytes = 160;
constexpr std::size_t max_agent_steps = 32;
constexpr std::size_t max_catalog_bytes = 4096;
constexpr ctx::MarkdownFileLabels agent_labels{
    .dir_label = "Agents",
    .missing_label = "Agent profile",
    .file_subject = "Agent profile",
    .file_open_subject = "agent profile",
    .max_bytes = max_agent_profile_bytes,
};

std::vector<std::string> parse_tools(std::string_view raw, const std::string& name) {
    raw = ctx::trim_inline(raw);
    if (raw.empty()) return {};
    if (raw.front() == '[' || raw.back() == ']') {
        if (raw.size() < 2 || raw.front() != '[' || raw.back() != ']')
            throw std::runtime_error("Invalid tools list in agent profile: " + name);
        raw = ctx::trim_inline(raw.substr(1, raw.size() - 2));
        if (raw.empty()) return {};
    }
    std::vector<std::string> tools;
    std::size_t pos = 0;
    for (;;) {
        const auto comma = raw.find(',', pos);
        const auto part = raw.substr(pos, comma == raw.npos ? raw.size() - pos : comma - pos);
        const auto tool = ctx::unquote_scalar(part);
        if (!valid_identifier(tool))
            throw std::runtime_error("Invalid tool identifier in agent profile: " + name);
        if (std::ranges::find(tools, tool) == tools.end()) tools.push_back(tool);
        if (comma == raw.npos) break;
        pos = comma + 1;
    }
    return tools;
}

std::size_t parse_max_steps(std::string_view raw, const std::string& name) {
    const auto text = ctx::unquote_scalar(raw);
    if (text.empty()) throw std::runtime_error("Empty max_steps in agent profile: " + name);
    std::size_t value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9')
            throw std::runtime_error("Invalid max_steps in agent profile: " + name);
        const auto digit = static_cast<std::size_t>(ch - '0');
        if (value > (max_agent_steps - digit) / 10)
            throw std::runtime_error("max_steps must be between 1 and 32 in agent profile: " + name);
        value = value * 10 + digit;
    }
    if (!value) throw std::runtime_error("max_steps must be between 1 and 32 in agent profile: " + name);
    return value;
}

AgentProfile parse_agent_document(const std::string& name, const std::string& source,
                                  const std::string& raw) {
    AgentProfile profile;
    profile.name = name;
    profile.source = source;
    profile.bytes = raw.size();

    auto parsed = ctx::split_frontmatter(raw);
    for (const auto& [key, raw_val] : parsed.fields) {
        if (key == "description") {
            const auto val = ctx::unquote_scalar(raw_val);
            if (!val.empty()) profile.description = ctx::single_line_summary(val, max_description_bytes);
        } else if (key == "tools") {
            profile.tools = parse_tools(raw_val, name);
        } else if (key == "max_steps") {
            const auto val = ctx::trim_inline(raw_val);
            if (!val.empty()) profile.max_steps = parse_max_steps(val, name);
        }
    }
    profile.instructions = std::string(ctx::trim_block(parsed.body));
    return profile;
}

} // namespace（匿名命名空间）

std::vector<AgentProfile> discover_agent_profiles(const fs::path& workspace_root) {
    return ctx::discover_markdown<AgentProfile>(workspace_root, "agents", agent_labels, max_agent_profiles,
                                                 parse_agent_document);
}

AgentProfile load_agent_profile(const fs::path& workspace_root, std::string_view name_view) {
    if (!valid_identifier(name_view))
        throw std::runtime_error("Invalid agent profile name.");
    const std::string name(name_view);
    if (const auto doc = ctx::find_markdown(workspace_root, "agents", agent_labels, name))
        return parse_agent_document(name, doc->source, doc->content);
    throw std::runtime_error("Agent profile not found: " + name);
}

std::string format_agent_catalog(const std::vector<AgentProfile>& profiles) {
    if (profiles.empty()) return {};
    constexpr std::string_view omitted_notice = "... (additional agents omitted)\n";
    std::string out = "Available custom agents (pass agent name to delegate_task):\n";
    for (const auto& profile : profiles) {
        std::string line = "- " + profile.name;
        if (!profile.source.empty()) line += " (" + profile.source + ")";
        if (!profile.description.empty())
            line += ": " + ctx::single_line_summary(profile.description, max_description_bytes);
        line.push_back('\n');
        if (out.size() + line.size() > max_catalog_bytes) {
            if (out.size() + omitted_notice.size() <= max_catalog_bytes) out += omitted_notice;
            break;
        }
        out += line;
    }
    return out;
}

} // namespace mint（命名空间结束）
