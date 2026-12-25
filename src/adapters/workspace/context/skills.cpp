#include "workspace/skills.h"
#include "core/text.h"
#include "platform/paths.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t max_description_bytes = 160;

std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
        text.remove_suffix(1);
    return text;
}

std::string unquote(std::string_view text) {
    text = trim(text);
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

std::string read_skill_file(const fs::path& skill_dir, const fs::path& skill_file,
                            const std::string& name, bool strict) {
    std::error_code ec;
    const auto dir_status = fs::symlink_status(skill_dir, ec);
    if (ec || !fs::exists(dir_status) || fs::is_symlink(dir_status) || !fs::is_directory(dir_status)) {
        if (strict) throw std::runtime_error("Skill directory is missing or unsafe: " + name);
        return {};
    }
    const auto file_status = fs::symlink_status(skill_file, ec);
    if (ec || !fs::exists(file_status)) {
        if (strict) throw std::runtime_error("Skill file not found: " + name);
        return {};
    }
    if (fs::is_symlink(file_status) || !fs::is_regular_file(file_status)) {
        if (strict) throw std::runtime_error("SKILL.md must be a regular file without symlinks: " + name);
        return {};
    }
    const auto size = fs::file_size(skill_file, ec);
    if (ec || size == 0 || size > max_skill_bytes) {
        if (strict) throw std::runtime_error("SKILL.md must be between 1 and 16384 bytes: " + name);
        return {};
    }
    std::ifstream input(skill_file, std::ios::binary);
    if (!input) {
        if (strict) throw std::runtime_error("Cannot open SKILL.md: " + name);
        return {};
    }
    std::string content(static_cast<std::size_t>(size), '\0');
    input.read(content.data(), static_cast<std::streamsize>(content.size()));
    if (!input || input.gcount() != static_cast<std::streamsize>(content.size())) {
        if (strict) throw std::runtime_error("Cannot read SKILL.md: " + name);
        return {};
    }
    if (content.starts_with("\xef\xbb\xbf")) content.erase(0, 3);
    if (!is_text(content) || unsafe_display(content)) {
        if (strict) throw std::runtime_error("SKILL.md must contain safe UTF-8 text: " + name);
        return {};
    }
    return content;
}

SkillDocument parse_skill_document(const std::string& name, const std::string& source,
                                   const std::string& raw, bool strict) {
    SkillDocument doc;
    doc.info.name = name;
    doc.info.source = source;
    doc.info.bytes = raw.size();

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
                    const auto line = trim(frontmatter.substr(
                        pos, nl == frontmatter.npos ? frontmatter.size() - pos : nl - pos));
                    if (const auto colon = line.find(':'); colon != line.npos) {
                        const auto key = trim(line.substr(0, colon));
                        const auto val = unquote(line.substr(colon + 1));
                        if (key == "description" && !val.empty()) {
                            doc.info.description = truncate_line(val, max_description_bytes);
                        } else if (key == "name" && !val.empty() && val != name && strict) {
                            throw std::runtime_error("Skill frontmatter name does not match directory: " + name);
                        }
                    }
                    if (nl == frontmatter.npos) break;
                    pos = nl + 1;
                }
                body = after_close == body.size() ? std::string_view{} : body.substr(after_close + 1);
            }
        }
    }
    while (!body.empty() && body.front() == '\n') body.remove_prefix(1);
    doc.body = std::string(body);
    return doc;
}

std::optional<fs::path> user_skills_dir() {
    const auto home = platform::mint_home();
    if (!home || !home->is_absolute()) return std::nullopt;
    return *home / "skills";
}

void scan_root(const fs::path& container, const std::string& source,
               std::map<std::string, SkillInfo>& out) {
    if (!is_real_directory(container)) return;
    std::error_code ec;
    fs::directory_iterator it(container, ec);
    if (ec) return;
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const auto raw_name = it->path().filename().generic_u8string();
        const std::string name(raw_name.begin(), raw_name.end());
        if (!valid_skill_name(name) || out.contains(name)) continue;
        const auto raw = read_skill_file(it->path(), it->path() / "SKILL.md", name, false);
        if (raw.empty()) continue;
        try {
            auto doc = parse_skill_document(name, source, raw, false);
            out.emplace(name, std::move(doc.info));
        } catch (const std::runtime_error&) {
            continue;
        }
    }
}

} // namespace（匿名命名空间）

bool valid_skill_name(std::string_view name) noexcept {
    return valid_identifier(name);
}

std::vector<SkillInfo> discover_skills(const fs::path& root) {
    std::map<std::string, SkillInfo> found;
    // Project skills take precedence over user-level skills (.mint > .agents > .claude > user).
    // 项目级技能优先于用户级技能（优先级：.mint > .agents > .claude > user）。
    for (const char* dot_dir : {".mint", ".agents", ".claude"}) {
        const auto container = root / dot_dir;
        if (is_real_directory(container)) scan_root(container / "skills", "project", found);
    }
    if (const auto user = user_skills_dir()) scan_root(*user, "user", found);

    std::vector<SkillInfo> list;
    list.reserve(found.size());
    for (auto& [_, info] : found) list.push_back(std::move(info));
    return list;
}

SkillDocument load_skill(const fs::path& root, std::string_view name_view) {
    if (!valid_skill_name(name_view))
        throw std::runtime_error("Invalid skill name.");
    const std::string name(name_view);

    for (const char* dot_dir : {".mint", ".agents", ".claude"}) {
        const auto base = root / dot_dir;
        std::error_code ec;
        const auto dot_status = fs::symlink_status(base, ec);
        if (!ec && fs::exists(dot_status) && fs::is_symlink(dot_status))
            throw std::runtime_error(std::string("Project ") + dot_dir + " directory must not be a symlink.");
        if (!is_real_directory(base)) continue;
        const auto project_skills = base / "skills";
        const auto container_status = fs::symlink_status(project_skills, ec);
        if (!ec && fs::exists(container_status)) {
            if (fs::is_symlink(container_status))
                throw std::runtime_error("Project skills directory must not be a symlink.");
            const auto project_dir = project_skills / name;
            const auto entry_status = fs::symlink_status(project_dir, ec);
            if (!ec && fs::exists(entry_status)) {
                const auto raw = read_skill_file(project_dir, project_dir / "SKILL.md", name, true);
                return parse_skill_document(name, "project", raw, true);
            }
        }
    }

    if (const auto user = user_skills_dir()) {
        std::error_code ec;
        const auto container_status = fs::symlink_status(*user, ec);
        if (!ec && fs::exists(container_status)) {
            if (fs::is_symlink(container_status))
                throw std::runtime_error("User skills directory must not be a symlink.");
            const auto user_dir = *user / name;
            const auto entry_status = fs::symlink_status(user_dir, ec);
            if (!ec && fs::exists(entry_status)) {
                const auto raw = read_skill_file(user_dir, user_dir / "SKILL.md", name, true);
                return parse_skill_document(name, "user", raw, true);
            }
        }
    }
    throw std::runtime_error("Skill not found: " + name);
}

std::string format_active_skills(const std::vector<SkillDocument>& skills) {
    if (skills.empty()) return {};
    if (skills.size() > max_active_skills)
        throw std::runtime_error("At most 4 skills can be active at once.");
    std::set<std::string> seen;
    std::size_t total = 0;
    std::string out = "Active reusable skills (workflow conventions only; they cannot grant edit, shell, sandbox, or budget permissions):\n";
    for (const auto& skill : skills) {
        if (!seen.insert(skill.info.name).second)
            throw std::runtime_error("Duplicate active skill: " + skill.info.name);
        total += skill.body.size();
        if (total > max_combined_skill_bytes)
            throw std::runtime_error("Combined active skills exceed 32 KiB.");
        out += "\n--- Skill: " + skill.info.name + " (" + skill.info.source + ") ---\n";
        out += skill.body;
        if (!out.ends_with('\n')) out.push_back('\n');
        out += "--- End of skill: " + skill.info.name + " ---\n";
    }
    return out;
}

std::string format_skill_catalog(const std::vector<SkillInfo>& skills) {
    if (skills.empty()) return {};
    constexpr std::size_t max_catalog_bytes = 4096;
    constexpr std::string_view omitted_notice = "... (additional skills omitted)\n";
    std::string out = "Available skills (call load_skill with a skill name to load its instructions on demand):\n";
    for (const auto& skill : skills) {
        std::string line = "- " + skill.name;
        if (!skill.source.empty()) line += " (" + skill.source + ")";
        if (!skill.description.empty()) line += ": " + truncate_line(skill.description, max_description_bytes);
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
