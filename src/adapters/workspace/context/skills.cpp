#include "workspace/skills.h"
#include "frontmatter.h"
#include "core/text.h"
#include "platform/paths.h"

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

namespace fs = std::filesystem;
namespace ctx = workspace_context;

constexpr std::size_t max_description_bytes = 160;
constexpr ctx::MarkdownFileLabels skill_labels{
    .dir_label = "Skill",
    .missing_label = "Skill file",
    .file_subject = "SKILL.md",
    .file_open_subject = "SKILL.md",
    .max_bytes = max_skill_bytes,
};

SkillDocument parse_skill_document(const std::string& name, const std::string& source,
                                   const std::string& raw, bool strict) {
    SkillDocument doc;
    doc.info.name = name;
    doc.info.source = source;
    doc.info.bytes = raw.size();

    auto parsed = ctx::split_frontmatter(raw);
    for (const auto& [key, raw_val] : parsed.fields) {
        const auto val = ctx::unquote_scalar(raw_val);
        if (key == "description" && !val.empty()) {
            doc.info.description = ctx::single_line_summary(val, max_description_bytes);
        } else if (key == "name" && !val.empty() && val != name && strict) {
            throw std::runtime_error("Skill frontmatter name does not match directory: " + name);
        }
    }
    std::string_view body = parsed.body;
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
    if (!ctx::is_real_directory(container)) return;
    std::error_code ec;
    fs::directory_iterator it(container, ec);
    if (ec) return;
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const auto raw_name = it->path().filename().generic_u8string();
        const std::string name(raw_name.begin(), raw_name.end());
        if (!valid_skill_name(name) || out.contains(name)) continue;
        const auto raw = ctx::read_checked_markdown(it->path(), it->path() / "SKILL.md", skill_labels, name, false);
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
        if (ctx::is_real_directory(container)) scan_root(container / "skills", "project", found);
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
        if (!ctx::is_real_directory(base)) continue;
        const auto project_skills = base / "skills";
        const auto container_status = fs::symlink_status(project_skills, ec);
        if (!ec && fs::exists(container_status)) {
            if (fs::is_symlink(container_status))
                throw std::runtime_error("Project skills directory must not be a symlink.");
            const auto project_dir = project_skills / name;
            const auto entry_status = fs::symlink_status(project_dir, ec);
            if (!ec && fs::exists(entry_status)) {
                const auto raw = ctx::read_checked_markdown(project_dir, project_dir / "SKILL.md", skill_labels, name, true);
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
                const auto raw = ctx::read_checked_markdown(user_dir, user_dir / "SKILL.md", skill_labels, name, true);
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
        if (!skill.description.empty()) line += ": " + ctx::single_line_summary(skill.description, max_description_bytes);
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
