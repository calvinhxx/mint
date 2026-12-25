#include "workspace/agents.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
using mint::test::check;

void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    mint::test::write_file(path, content);
}

const mint::AgentProfile* find_profile(const std::vector<mint::AgentProfile>& profiles,
                                       const std::string& name) {
    for (const auto& profile : profiles) {
        if (profile.name == name) return &profile;
    }
    return nullptr;
}

} // namespace（匿名命名空间）

int main() {
    const mint::test::TempDir root("agents");
    const auto home = root.path / "mint-home";
    const auto ws = root.path / "project";
    fs::create_directories(ws);
    const mint::test::EnvVar mint_home("MINT_HOME", home);

    // Discovery must be read-only and create no directories.
    // 代理配置发现必须只读，不得创建任何目录。
    check(mint::discover_agent_profiles(ws).empty(), "Expected no agent profiles initially");
    check(!fs::exists(home) && !fs::exists(ws / ".mint"), "Discovery created unexpected directories");

    // Verify precedence across .mint > .agents > .claude > $MINT_HOME/agents.
    // 验证目录优先级：.mint > .agents > .claude > $MINT_HOME/agents。
    write_file(ws / ".mint/agents/reviewer.md",
               "---\n"
               "description: \"Mint reviewer\"\n"
               "tools: [read_file, grep_files]\n"
               "max_steps: 4\n"
               "---\n\n"
               "Focus on correctness bugs.\n");
    write_file(ws / ".agents/agents/reviewer.md",
               "---\n"
               "description: Agents reviewer\n"
               "---\n"
               "Should be shadowed by .mint.\n");
    write_file(ws / ".agents/agents/planner.md",
               "---\n"
               "description: Planner helper\n"
               "tools: read_file, find_files, read_file\n"
               "max_steps: 6\n"
               "---\n"
               "  Draft concise plans.  \n");
    write_file(ws / ".claude/agents/planner.md",
               "---\n"
               "description: Claude planner\n"
               "---\n"
               "Should be shadowed by .agents.\n");
    write_file(ws / ".claude/agents/auditor.md",
               "---\n"
               "description: Security auditor\n"
               "tools: []\n"
               "---\n"
               "Audit trust boundaries.\n");
    write_file(home / "agents/auditor.md",
               "---\n"
               "description: User auditor\n"
               "---\n"
               "Should be shadowed by .claude.\n");
    write_file(home / "agents/user-helper.md",
               "Plain instructions without frontmatter.\n");

    const auto found = mint::discover_agent_profiles(ws);
    check(found.size() == 4, "Expected four deduplicated agent profiles");

    const auto* reviewer = find_profile(found, "reviewer");
    check(reviewer != nullptr && reviewer->source == "project" &&
              reviewer->description == "Mint reviewer" &&
              reviewer->tools == std::vector<std::string>{"read_file", "grep_files"} &&
              reviewer->max_steps == 4 &&
              reviewer->instructions == "Focus on correctness bugs.",
          "Unexpected reviewer profile");

    const auto* planner = find_profile(found, "planner");
    check(planner != nullptr && planner->source == "project" &&
              planner->description == "Planner helper" &&
              planner->tools == std::vector<std::string>{"read_file", "find_files"} &&
              planner->max_steps == 6 &&
              planner->instructions == "Draft concise plans.",
          "Unexpected planner profile");

    const auto* auditor = find_profile(found, "auditor");
    check(auditor != nullptr && auditor->source == "project" &&
              auditor->description == "Security auditor" &&
              auditor->tools.empty() && !auditor->max_steps.has_value() &&
              auditor->instructions == "Audit trust boundaries.",
          "Unexpected auditor profile");

    const auto* user_helper = find_profile(found, "user-helper");
    check(user_helper != nullptr && user_helper->source == "user" &&
              user_helper->description.empty() && user_helper->tools.empty() &&
              !user_helper->max_steps.has_value() &&
              user_helper->instructions == "Plain instructions without frontmatter.",
          "Unexpected user-helper profile");

    const auto loaded = mint::load_agent_profile(ws, "reviewer");
    check(loaded.name == "reviewer" && loaded.max_steps == 4, "Unexpected load_agent_profile result");

    // Reject invalid names, invalid frontmatter, oversized files, non-md files, and symlinks.
    // 拒绝非法名称、非法 frontmatter、超大文件、非 .md 文件以及符号链接。
    for (const auto* bad_name : {"", "../escape", "bad/name", "has space"}) {
        mint::test::expect_error([&] { static_cast<void>(mint::load_agent_profile(ws, bad_name)); });
    }
    write_file(ws / ".mint/agents/ignored.txt", "Not markdown.\n");
    write_file(ws / ".mint/agents/bad-steps.md", "---\nmax_steps: 33\n---\nbody\n");
    write_file(ws / ".mint/agents/zero-steps.md", "---\nmax_steps: 0\n---\nbody\n");
    write_file(ws / ".mint/agents/bad-tools.md", "---\ntools: [read_file, ../evil]\n---\nbody\n");
    write_file(ws / ".mint/agents/too-big.md", std::string(mint::max_agent_profile_bytes + 1, 'x'));
    write_file(ws / ".mint/agents/empty.md", "");

    for (const auto* bad_file : {"bad-steps", "zero-steps", "bad-tools", "too-big", "empty"}) {
        mint::test::expect_error([&] { static_cast<void>(mint::load_agent_profile(ws, bad_file)); });
    }
    check(mint::discover_agent_profiles(ws).size() == 4, "Invalid agent files should be skipped during discovery");

    std::error_code ec;
    fs::create_symlink(ws / ".mint/agents/reviewer.md", ws / ".mint/agents/link-agent.md", ec);
    if (!ec) {
        mint::test::expect_error([&] { static_cast<void>(mint::load_agent_profile(ws, "link-agent")); });
        check(find_profile(mint::discover_agent_profiles(ws), "link-agent") == nullptr,
              "Symlinked agent profile should be skipped during discovery");
    }

    // Verify 32-profile cap and catalog formatting with 4 KiB bound.
    // 验证 32 个配置数量上限以及带 4 KiB 上限的目录格式化。
    check(mint::format_agent_catalog({}).empty(), "Empty agent catalog should be empty");
    const auto catalog = mint::format_agent_catalog(found);
    check(catalog.find("Available custom agents (pass agent name to delegate_task):") != std::string::npos &&
              catalog.find("- reviewer (project): Mint reviewer") != std::string::npos &&
              catalog.find("- user-helper (user)") != std::string::npos,
          "Agent catalog missing expected entries");

    const auto cap_ws = root.path / "cap-project";
    for (int i = 0; i < 40; ++i) {
        const auto suffix = (i < 10 ? "0" : "") + std::to_string(i);
        write_file(cap_ws / ".mint/agents" / ("agent-" + suffix + ".md"),
                   "---\ndescription: " + std::string(140, 'd') + "\n---\nbody\n");
    }
    const auto capped = mint::discover_agent_profiles(cap_ws);
    check(capped.size() == mint::max_agent_profiles, "Expected discovery cap of 32 profiles");
    const auto bounded = mint::format_agent_catalog(capped);
    check(!bounded.empty() && bounded.size() <= 4096, "Agent catalog exceeded 4 KiB bound");
}
