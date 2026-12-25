#include "workspace/agents.h"
#include "core/text.h"
#include "platform/paths.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mint {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t max_description_bytes = 160;
constexpr std::size_t max_agent_steps = 32;
constexpr std::size_t max_catalog_bytes = 4096;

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

std::string unquote(std::string_view text) {
    text = trim_inline(text);
    if (text.size() >= 2 &&
        ((text.front() == '"' && text.back() == '"') || (text.front() == '\'' && text.back() == '\''))) {
        text = text.substr(1, text.size() - 2);
    }
    return std::string(text);
}

std::string truncate_line(std::string_view raw, std::size_t limit) {
    auto cleaned = clean_output(raw);
    for (char& ch : cleaned) {
        if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
    }
    return truncate_utf8(cleaned, limit);
}

bool is_real_directory(const fs::path& path) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    return !ec && fs::exists(status) && !fs::is_symlink(status) && fs::is_directory(status);
}

std::string read_agent_file(const fs::path& container, const fs::path& file,
                            const std::string& name, bool strict) {
    std::error_code ec;
    const auto dir_status = fs::symlink_status(container, ec);
    if (ec || !fs::exists(dir_status) || fs::is_symlink(dir_status) || !fs::is_directory(dir_status)) {
        if (strict) throw std::runtime_error("Agents directory is missing or unsafe: " + name);
        return {};
    }
    const auto file_status = fs::symlink_status(file, ec);
    if (ec || (!fs::is_symlink(file_status) && !fs::exists(file_status))) {
        if (strict) throw std::runtime_error("Agent profile not found: " + name);
        return {};
    }
    if (fs::is_symlink(file_status) || !fs::is_regular_file(file_status)) {
        if (strict) throw std::runtime_error("Agent profile must be a regular file without symlinks: " + name);
        return {};
    }
    const auto size = fs::file_size(file, ec);
    if (ec || size == 0 || size > max_agent_profile_bytes) {
        if (strict) throw std::runtime_error("Agent profile must be between 1 and 16384 bytes: " + name);
        return {};
    }
    std::ifstream input(file, std::ios::binary);
    if (!input) {
        if (strict) throw std::runtime_error("Cannot open agent profile: " + name);
        return {};
    }
    std::string content(static_cast<std::size_t>(size), '\0');
    input.read(content.data(), static_cast<std::streamsize>(content.size()));
    if (!input || input.gcount() != static_cast<std::streamsize>(content.size())) {
        if (strict) throw std::runtime_error("Cannot read agent profile: " + name);
        return {};
    }
    if (content.starts_with("\xef\xbb\xbf")) content.erase(0, 3);
    if (!is_text(content) || unsafe_display(content)) {
        if (strict) throw std::runtime_error("Agent profile must contain safe UTF-8 text: " + name);
        return {};
    }
    return content;
}

std::vector<std::string> parse_tools(std::string_view raw, const std::string& name) {
    raw = trim_inline(raw);
    if (raw.empty()) return {};
    if (raw.front() == '[' || raw.back() == ']') {
        if (raw.size() < 2 || raw.front() != '[' || raw.back() != ']')
            throw std::runtime_error("Invalid tools list in agent profile: " + name);
        raw = trim_inline(raw.substr(1, raw.size() - 2));
        if (raw.empty()) return {};
    }
    std::vector<std::string> tools;
    std::size_t pos = 0;
    for (;;) {
        const auto comma = raw.find(',', pos);
        const auto part = raw.substr(pos, comma == raw.npos ? raw.size() - pos : comma - pos);
        const auto tool = unquote(part);
        if (!valid_identifier(tool))
            throw std::runtime_error("Invalid tool identifier in agent profile: " + name);
        if (std::ranges::find(tools, tool) == tools.end()) tools.push_back(tool);
        if (comma == raw.npos) break;
        pos = comma + 1;
    }
    return tools;
}

std::size_t parse_max_steps(std::string_view raw, const std::string& name) {
    const auto text = unquote(raw);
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

    std::string normalized;
    normalized.reserve(raw.size());
    for (const char ch : raw) {
        if (ch != '\r') normalized.push_back(ch);
    }

    std::string_view body = normalized;
    if (body.starts_with("---\n")) {
        const auto close = body.find("\n---", 4);
        if (close != body.npos) {
            const auto after_close = close + 4;
            if (after_close == body.size() || body[after_close] == '\n') {
                const auto frontmatter = body.substr(4, close - 4);
                std::size_t pos = 0;
                while (pos < frontmatter.size()) {
                    const auto nl = frontmatter.find('\n', pos);
                    const auto line = trim_inline(frontmatter.substr(
                        pos, nl == frontmatter.npos ? frontmatter.size() - pos : nl - pos));
                    if (const auto colon = line.find(':'); colon != line.npos) {
                        const auto key = trim_inline(line.substr(0, colon));
                        const auto raw_val = line.substr(colon + 1);
                        if (key == "description") {
                            const auto val = unquote(raw_val);
                            if (!val.empty()) profile.description = truncate_line(val, max_description_bytes);
                        } else if (key == "tools") {
                            profile.tools = parse_tools(raw_val, name);
                        } else if (key == "max_steps") {
                            const auto val = trim_inline(raw_val);
                            if (!val.empty()) profile.max_steps = parse_max_steps(val, name);
                        }
                    }
                    if (nl == frontmatter.npos) break;
                    pos = nl + 1;
                }
                body = after_close == body.size() ? std::string_view{} : body.substr(after_close + 1);
            }
        }
    }
    profile.instructions = std::string(trim_block(body));
    return profile;
}

std::optional<fs::path> user_agents_dir() {
    const auto home = platform::mint_home();
    if (!home || !home->is_absolute()) return std::nullopt;
    return *home / "agents";
}

void scan_root(const fs::path& container, const std::string& source,
               std::map<std::string, AgentProfile>& out) {
    if (!is_real_directory(container) || out.size() >= max_agent_profiles) return;
    std::error_code ec;
    fs::directory_iterator it(container, ec);
    if (ec) return;
    std::vector<std::pair<std::string, fs::path>> candidates;
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const auto raw_name = it->path().filename().generic_u8string();
        const std::string filename(raw_name.begin(), raw_name.end());
        if (!filename.ends_with(".md") || filename.size() <= 3) continue;
        const std::string name = filename.substr(0, filename.size() - 3);
        if (!valid_identifier(name) || out.contains(name)) continue;
        candidates.emplace_back(name, it->path());
    }
    // Sort candidates so the max_agent_profiles cap is deterministic across filesystems.
    // 对候选文件排序，确保 max_agent_profiles 上限在不同文件系统上结果一致。
    std::ranges::sort(candidates, {}, &std::pair<std::string, fs::path>::first);
    for (const auto& [name, path] : candidates) {
        if (out.size() >= max_agent_profiles) break;
        const auto raw = read_agent_file(container, path, name, false);
        if (raw.empty()) continue;
        try {
            out.emplace(name, parse_agent_document(name, source, raw));
        } catch (const std::runtime_error&) {
            continue;
        }
    }
}

} // namespace（匿名命名空间）

std::vector<AgentProfile> discover_agent_profiles(const fs::path& workspace_root) {
    std::map<std::string, AgentProfile> found;
    // Project profiles take precedence over user-level profiles (.mint > .agents > .claude > user).
    // 项目级代理配置优先于用户级配置（优先级：.mint > .agents > .claude > user）。
    for (const char* dot_dir : {".mint", ".agents", ".claude"}) {
        const auto container = workspace_root / dot_dir;
        if (is_real_directory(container)) scan_root(container / "agents", "project", found);
    }
    if (const auto user = user_agents_dir()) scan_root(*user, "user", found);

    std::vector<AgentProfile> list;
    list.reserve(found.size());
    for (auto& [_, profile] : found) list.push_back(std::move(profile));
    return list;
}

AgentProfile load_agent_profile(const fs::path& workspace_root, std::string_view name_view) {
    if (!valid_identifier(name_view))
        throw std::runtime_error("Invalid agent profile name.");
    const std::string name(name_view);
    const std::string filename = name + ".md";

    for (const char* dot_dir : {".mint", ".agents", ".claude"}) {
        const auto base = workspace_root / dot_dir;
        std::error_code ec;
        const auto dot_status = fs::symlink_status(base, ec);
        if (!ec && fs::is_symlink(dot_status))
            throw std::runtime_error(std::string("Project ") + dot_dir + " directory must not be a symlink.");
        if (!is_real_directory(base)) continue;
        const auto container = base / "agents";
        const auto container_status = fs::symlink_status(container, ec);
        if (!ec && (fs::is_symlink(container_status) || fs::exists(container_status))) {
            if (fs::is_symlink(container_status))
                throw std::runtime_error("Project agents directory must not be a symlink.");
            const auto file = container / filename;
            const auto file_status = fs::symlink_status(file, ec);
            if (!ec && (fs::is_symlink(file_status) || fs::exists(file_status))) {
                const auto raw = read_agent_file(container, file, name, true);
                return parse_agent_document(name, "project", raw);
            }
        }
    }

    if (const auto user = user_agents_dir()) {
        std::error_code ec;
        const auto container_status = fs::symlink_status(*user, ec);
        if (!ec && (fs::is_symlink(container_status) || fs::exists(container_status))) {
            if (fs::is_symlink(container_status))
                throw std::runtime_error("User agents directory must not be a symlink.");
            const auto file = *user / filename;
            const auto file_status = fs::symlink_status(file, ec);
            if (!ec && (fs::is_symlink(file_status) || fs::exists(file_status))) {
                const auto raw = read_agent_file(*user, file, name, true);
                return parse_agent_document(name, "user", raw);
            }
        }
    }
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
            line += ": " + truncate_line(profile.description, max_description_bytes);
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
