#include "workspace/skills.h"
#include "workspace/custom_commands.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <filesystem>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {
using mint::test::check;

void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    mint::test::write_file(path, content);
}

} // namespace（匿名命名空间）

int main() {
    const mint::test::TempDir root("skills");
    const auto home = root.path / "mint-home";
    const auto ws = root.path / "project";
    fs::create_directories(ws);
    const mint::test::EnvVar mint_home("MINT_HOME", home);

    // Discovery must be read-only and create no directories.
    // 技能发现必须只读，不得创建任何目录。
    check(mint::discover_skills(ws).empty(), "Expected no skills initially");
    check(!fs::exists(home) && !fs::exists(ws / ".mint"), "Discovery created unexpected directories");

    write_file(ws / ".mint/skills/shared/SKILL.md",
               "---\nname: shared\ndescription: \"Project override\"\n---\nUse project rule.\n");
    write_file(home / "skills/shared/SKILL.md",
               "---\ndescription: User copy\n---\nUse user rule.\n");
    write_file(home / "skills/user-only/SKILL.md",
               "---\ndescription: Helper workflow\n---\nRun checks carefully.\n");

    const auto found = mint::discover_skills(ws);
    check(found.size() == 2, "Expected two deduplicated skills");
    check(found[0].name == "shared" && found[0].source == "project" &&
           found[0].description == "Project override", "Project skill should override user skill");
    check(found[1].name == "user-only" && found[1].source == "user", "Missing user-only skill");

    const auto doc = mint::load_skill(ws, "shared");
    check(doc.body == "Use project rule.\n", "Unexpected skill body");
    const auto formatted = mint::format_active_skills({doc, mint::load_skill(ws, "user-only")});
    check(formatted.find("cannot grant edit") != std::string::npos &&
           formatted.find("Use project rule.") != std::string::npos &&
           formatted.find("Run checks carefully.") != std::string::npos, "Unexpected formatted skills");

    // Reject invalid names, mismatched frontmatter, oversized files, and symlinks.
    // 拒绝非法名称、名称不匹配的 frontmatter、超大文件以及符号链接。
    check(!mint::valid_skill_name("../escape") && !mint::valid_skill_name(""), "Invalid name accepted");
    write_file(ws / ".mint/skills/bad-name/SKILL.md", "---\nname: other\n---\nbody\n");
    bool bad_name_rejected = false;
    try { static_cast<void>(mint::load_skill(ws, "bad-name")); } catch (const std::runtime_error&) { bad_name_rejected = true; }
    check(bad_name_rejected, "Mismatched frontmatter name accepted");

    write_file(ws / ".mint/skills/too-big/SKILL.md", std::string(16385, 'x'));
    bool big_rejected = false;
    try { static_cast<void>(mint::load_skill(ws, "too-big")); } catch (const std::runtime_error&) { big_rejected = true; }
    check(big_rejected, "Oversized skill accepted");

    std::error_code ec;
    fs::create_directories(ws / ".mint/skills/link-skill", ec);
    fs::create_symlink(ws / ".mint/skills/shared/SKILL.md", ws / ".mint/skills/link-skill/SKILL.md", ec);
    if (!ec) {
        bool link_rejected = false;
        try { static_cast<void>(mint::load_skill(ws, "link-skill")); } catch (const std::runtime_error&) { link_rejected = true; }
        check(link_rejected, "Symlinked SKILL.md accepted");
    }

    // Verify progressive skill catalog formatting and 4 KiB cap.
    // 验证渐进式技能目录格式化及 4 KiB 上限。
    check(mint::format_skill_catalog({}).empty(), "Empty skill catalog should be empty");
    const auto catalog = mint::format_skill_catalog(found);
    check(catalog.find("load_skill") != std::string::npos &&
          catalog.find("shared (project): Project override") != std::string::npos &&
          catalog.find("user-only (user): Helper workflow") != std::string::npos,
          "Skill catalog missing entries");
    std::vector<mint::SkillInfo> many;
    for (int i = 0; i < 60; ++i)
        many.push_back({"skill-" + std::to_string(i), std::string(120, 'd'), "project", 100});
    const auto bounded = mint::format_skill_catalog(many);
    check(!bounded.empty() && bounded.size() <= 4096, "Skill catalog exceeded 4 KiB bound");

    // Verify custom slash command discovery, precedence, argument expansion, and safety bounds.
    // 验证自定义斜杠命令的发现、优先级、参数展开以及安全上限校验。
    check(mint::discover_custom_commands(ws).empty(), "Expected no custom commands initially");
    write_file(ws / ".mint/commands/deploy.md",
               "---\ndescription: \"Project deploy\"\nargument_hint: \"<env>\"\n---\nDeploy target: $ARGUMENTS.\nCheck $ARGUMENTS health.\n");
    write_file(ws / ".agents/commands/deploy.md",
               "---\ndescription: Lower priority\n---\nIgnored.\n");
    write_file(ws / ".claude/commands/review-pr.md",
               "---\ndescription: Review pull request\nargument-hint: \"[branch]\"\n---\nInspect diff carefully.\n");
    write_file(home / "commands/deploy.md",
               "---\ndescription: User copy\n---\nUser fallback.\n");
    write_file(home / "commands/notes.md",
               "---\ndescription: User notes\n---\nSummarize open TODOs.\n");

    const auto cmds = mint::discover_custom_commands(ws);
    check(cmds.size() == 3, "Expected three deduplicated custom commands");
    check(cmds[0].name == "deploy" && cmds[0].source == "project" &&
          cmds[0].description == "Project deploy" && cmds[0].argument_hint == "<env>",
          "Project .mint command should override .agents and user commands");
    check(cmds[1].name == "notes" && cmds[1].source == "user", "Missing user command");
    check(cmds[2].name == "review-pr" && cmds[2].source == "project" &&
          cmds[2].argument_hint == "[branch]", "Missing .claude command or hyphenated argument-hint");

    const auto deploy_doc = mint::load_custom_command(ws, "deploy");
    check(mint::expand_custom_command(deploy_doc, "staging") ==
          "Deploy target: staging.\nCheck staging health.", "$ARGUMENTS substitution failed");
    const auto review_doc = mint::load_custom_command(ws, "review-pr");
    check(mint::expand_custom_command(review_doc, "main") ==
          "Inspect diff carefully.\n\nArguments: main", "Fallback Arguments append failed");
    check(mint::expand_custom_command(review_doc, "") == "Inspect diff carefully.",
          "Empty argument should not append Arguments line");
    check(!mint::try_load_custom_command(ws, "nonexistent").has_value(),
          "Missing custom command should return nullopt");

    write_file(ws / ".mint/commands/oversized.md", std::string(16385, 'x'));
    bool oversized_cmd_rejected = false;
    try { static_cast<void>(mint::load_custom_command(ws, "oversized")); }
    catch (const std::runtime_error&) { oversized_cmd_rejected = true; }
    check(oversized_cmd_rejected, "Oversized custom command accepted");
    write_file(ws / ".mint/commands/empty-meta.md", "---\r\n---\r\nRun $ARGUMENTS $ARGUMENTS");
    const auto repeated = mint::load_custom_command(ws, "empty-meta");
    check(mint::expand_custom_command(repeated, "tests") == "Run tests tests");
    mint::test::expect_error([&] { mint::expand_custom_command(repeated, std::string(600000, 'x')); });

    fs::create_symlink(ws / ".mint/commands/deploy.md", ws / ".mint/commands/link-cmd.md", ec);
    if (!ec) {
        bool link_cmd_rejected = false;
        try { static_cast<void>(mint::load_custom_command(ws, "link-cmd")); }
        catch (const std::runtime_error&) { link_cmd_rejected = true; }
        check(link_cmd_rejected, "Symlinked custom command accepted");
    }
}
