#include "cli/cli_options.h"
#include "support/check.h"

#include <initializer_list>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace mint;

// These ASCII flags exercise both argv and Windows wide argv without starting the CLI.
// 用 ASCII 参数同时覆盖普通 argv 和 Windows 宽字符 argv，无需启动 CLI。
CliOptions parse(std::initializer_list<std::string_view> args) {
    std::vector<std::basic_string<CliChar>> storage;
    for (auto arg : args) storage.emplace_back(arg.begin(), arg.end());
    std::vector<const CliChar*> argv;
    for (const auto& arg : storage) argv.push_back(arg.c_str());
    return parse_cli_options(static_cast<int>(argv.size()), argv.data());
}

using mint::test::check;

void rejected(std::initializer_list<std::string_view> args, std::source_location where = std::source_location::current()) {
    mint::test::expect_error([&] { parse(args); }, where);
}

} // namespace（匿名命名空间）

int main() {
    check(parse({"mint", "--help"}).action == CliAction::Help);
    check(parse({"mint", "--version"}).action == CliAction::Version);
    check(parse({"mint", "-V"}).action == CliAction::Version);
    check(parse({"mint", "--", "--version"}).question == "--version");
    rejected({"mint", "--version", "question"});
    rejected({"mint", "--doctor", "--version"});
    check(parse({"mint", "--sessions"}).action == CliAction::Sessions);
    const auto writers = parse({"mint", "--edit", "--delegate-edit", "--durable", "work"});
    check(writers.delegate_edit && writers.models.delegation && writers.models.parallel_subagents);
    check(!parse({"mint", "--edit", "--delegate", "--parallel-subagents"}).delegate_edit);
    check(parse({"mint", "--delegate-edit", "--parallel-subagents", "--edit", "--delegate"}).delegate_edit);
    rejected({"mint", "--delegate-edit", "work"});
    rejected({"mint", "--delegate-edit", "--edit", "--delegate-edit"});
    rejected({"mint", "--delegate-edit", "--edit", "--serve"});
    const auto durable = parse({"mint", "--durable", "--delegate", "--parallel-subagents", "--json", "work"});
    check(durable.durable && durable.auto_session && durable.models.parallel_subagents && durable.json);
    check(parse({"mint", "--durable", "--plan", "--auto-session"}).auto_session);
    check(!parse({"mint", "--durable", "--session", "topic", "plan"}).auto_session);
    check(!parse({"mint", "--resume-last", "--durable"}).auto_session);
    const auto resumed = parse({"mint", "--resume", "topic", "--durable", "--continue"});
    check(resumed.continue_task && resumed.durable && resumed.resume && !resumed.auto_session);
    check(!parse({"mint", "--resume", "topic", "--continue"}).durable);
    rejected({"mint", "--durable", "--durable"});
    rejected({"mint", "--durable", "--serve"});
    rejected({"mint", "--durable", "--review"});
    rejected({"mint", "--durable", "--output-schema", "schema.json", "work"});
    rejected({"mint", "--durable", "--attach", "a.png", "work"});
    rejected({"mint", "--durable", "--continue"});
    rejected({"mint", "--durable", "--auto-session", "--resume", "topic"});
    const auto status = parse({"mint", "--cwd", "elsewhere", "--task-status", "--resume", "topic", "--json"});
    check(status.action == CliAction::TaskStatus && status.resume && status.session == "topic" &&
          status.cwd == "elsewhere" && status.json);
    rejected({"mint", "--task-status"});
    rejected({"mint", "--session", "topic", "--task-status"});
    rejected({"mint", "--resume", "topic", "--task-status", "--continue"});
    rejected({"mint", "--resume", "topic", "--task-status", "hello"});
    rejected({"mint", "--resume", "topic", "--task-status", "--durable"});
    rejected({"mint", "--resume", "topic", "--task-status", "--json", "--stream"});
    rejected({"mint", "--resume", "topic", "--task-status", "--delegate"});
    rejected({"mint", "--resume", "topic", "--task-status", "--trust-project"});
    rejected({"mint", "--resume", "topic", "--task-status", "--provider", "openai"});
    rejected({"mint", "--resume", "topic", "--task-status", "--edit"});
    rejected({"mint", "--resume", "topic", "--task-status", "--hook", "pre_turn=echo blocked"});
    check(parse({"mint", "--instructions"}).action == CliAction::Instructions);
    check(parse({"mint"}).project_instructions);
    const auto disabled = parse({"mint", "--no-project-instructions", "inspect"});
    check(!disabled.project_instructions && disabled.question == "inspect");
    const auto escaped = parse({"mint", "--", "--no-project-instructions"});
    check(escaped.project_instructions && escaped.question == "--no-project-instructions");
    rejected({"mint", "--no-project-instructions", "--no-project-instructions"});
    const auto scoped = parse({"mint", "--instructions", "src/ui"});
    check(scoped.action == CliAction::Instructions && scoped.scope == "src/ui" && !scoped.question);
    const auto before = parse({"mint", "-C", "other", "--instructions", "src/ui"});
    const auto after = parse({"mint", "--instructions", "src/ui", "--cwd", "other"});
    check(before.action == scoped.action && before.scope == scoped.scope && before.cwd == "other");
    check(after.action == scoped.action && after.scope == scoped.scope && after.cwd == "other");
    check(!parse({"mint", "--instructions", "-C", "other"}).scope);
    check(parse({"mint", "--scope", "nested/dir", "inspect"}).scope == "nested/dir");
    rejected({"mint", "--instructions", ""});
    rejected({"mint", "--instructions", "--no-project-instructions"});
    rejected({"mint", "--instructions", "--scope", "src"});
    rejected({"mint", "--scope", "src", "--instructions", "lib"});
    rejected({"mint", "--instructions", "--edit"});
    rejected({"mint", "--instructions", "question", "other"});
    rejected({"mint", "--scope", "src", "--no-project-instructions"});
    rejected({"mint", "--scope", "src", "--scope", "lib"});
    rejected({"mint", "--scope"});
    rejected({"mint", "--verify", "true", "check"});
    rejected({"mint", "--shell", "--verify"});
    rejected({"mint", "--shell", "--verify", "true", "--verify", "true"});
    rejected({"mint", "--shell", "--verify", "true", "--models"});
    check(!parse({"mint"}).semantic_summary);
    const auto semantic = parse({"mint", "--summary", "semantic", "--resume", "topic", "continue"});
    check(semantic.semantic_summary && semantic.resume && semantic.session == "topic" &&
          semantic.question == "continue");
    check(!parse({"mint", "--summary", "local"}).semantic_summary);
    const auto literal_mode = parse({"mint", "--", "--summary", "semantic"});
    check(!literal_mode.semantic_summary && literal_mode.question == "--summary semantic");
    rejected({"mint", "--summary"});
    rejected({"mint", "--summary", ""});
    rejected({"mint", "--summary", "unknown"});
    rejected({"mint", "--summary", "local", "--summary", "semantic"});
    rejected({"mint", "--summary", "semantic", "--summary", "semantic"});
    rejected({"mint", "--doctor", "--summary", "semantic"});
    rejected({"mint", "--summary", "local", "--list-models"});
    rejected({"mint", "--models", "--summary", "semantic"});
    check(parse({"mint", "--doctor"}).action == CliAction::Doctor);
    check(parse({"mint", "--sync-models"}).action == CliAction::SyncModels);
    rejected({"mint", "--sync-models", "prompt"});
    const auto listing = parse({"mint", "--list-models", "--provider", "openai-compatible"});
    check(listing.action == CliAction::ListModels && listing.models.primary.provider == "openai-compatible");
    rejected({"mint", "--list-models", "--models"});
    rejected({"mint", "--doctor", "--list-models"});
    rejected({"mint", "--list-models", "question"});
    rejected({"mint", "--list-models", "--session", "topic"});
    rejected({"mint", "--models", "question"});
    rejected({"mint", "--models", "--session", "topic"});
    rejected({"mint", "--models", "--resume", "topic"});
    const auto probe = parse({"mint", "--doctor", "network", "--provider", "anthropic"});
    check(probe.action == CliAction::DoctorNetwork && !probe.question && probe.models.primary.provider == "anthropic");
    check(parse({"mint", "--", "--doctor", "network"}).question == "--doctor network");
    check(!parse({"mint"}).question);
    check(!parse({"mint"}).trace && parse({"mint", "--trace", "inspect"}).trace);
    check(parse({"mint", "--", "--trace"}).question == "--trace");
    check(parse({"mint", ""}).question == "");
    check(parse({"mint", "--", "--shell", "example"}).question == "--shell example");
    const auto literal = parse({"mint", "explain", "--edit"});
    check(!literal.editing && literal.question == "explain --edit");
    const auto cli = parse({"mint", "--resume", "topic", "--delegate", "--parallel-subagents",
                            "--provider", "openai", "--subagent-model", "first",
                            "--subagent2-provider", "anthropic", "--subagent2-model", "second", "inspect"});
    check(cli.resume && cli.session == "topic" && cli.question == "inspect");
    check(cli.models.delegation && cli.models.parallel_subagents && cli.models.primary.provider == "openai");
    check(cli.models.children[0].model == "first" && cli.models.children[1].model == "second");
    check(cli.models.children[1].provider == "anthropic" && !cli.models.primary.model);
    rejected({"mint", "--"});
    rejected({"mint", "--edit", "--edit"});
    rejected({"mint", "--trace", "--trace"});
    rejected({"mint", "--resume", "a", "--session", "b"});
    rejected({"mint", "--model"});
    rejected({"mint", "--doctor", "unknown"});
    rejected({"mint", "--doctor", "network", "question"});
    rejected({"mint", "--doctor", "--session", "a"});
    rejected({"mint", "--models", "--doctor"});
    check(!parse({"mint"}).json && parse({"mint", "--json", "inspect"}).json);
    check(parse({"mint", "--json", "--stream", "inspect"}).stream);
    rejected({"mint", "--stream", "inspect"});
    rejected({"mint", "--json", "--stream", "--stream", "inspect"});
    rejected({"mint", "--review", "preview", "--json"});
    rejected({"mint", "--review", "extra", "question"});
    rejected({"mint", "--review", "--edit"});
    rejected({"mint", "--review", "--shell"});
    check(parse({"mint", "--", "--json"}).question == "--json");
    check(parse({"mint", "--provider", "openai-chat", "inspect"}).models.primary.provider == "openai-chat");
    rejected({"mint", "--sandbox", "read-only", "inspect"});
    rejected({"mint", "--shell", "--sandbox"});
    rejected({"mint", "--shell", "--sandbox", "invalid", "inspect"});
    rejected({"mint", "--shell", "--sandbox", "read-only", "--sandbox", "off", "inspect"});
    rejected({"mint", "--shell", "--sandbox", "read-only", "--models"});
    rejected({"mint", "--json", "--json"});
    rejected({"mint", "--json", "--edit", "inspect"});
    rejected({"mint", "--json", "--shell", "inspect"});
    rejected({"mint", "--json", "--models"});
    rejected({"mint", "--json", "--list-models"});
    rejected({"mint", "--json", "--doctor"});
    rejected({"mint", "--json", "--doctor", "network"});
    rejected({"mint", "--json", "--instructions"});
    rejected({"mint", "--json", "--sessions"});
    rejected({"mint", "--json", "--sync-models"});
    rejected({"mint", "--doctor", "network", "--models"});
    rejected({"mint", "--doctor", "--doctor"});

    const auto structured = parse({"mint", "--output-schema", "schema.json", "--json", "inspect"});
    check(structured.output_schema == "schema.json" && structured.json && structured.question == "inspect");
    const auto reasoned = parse({"mint", "--reasoning-effort", "high", "--show-thinking", "inspect"});
    check(reasoned.reasoning_effort == "high" && reasoned.show_thinking);
    for (const auto* level : {"default", "minimal", "xhigh", "max"})
        check(parse({"mint", "--reasoning-effort", level, "inspect"}).reasoning_effort == level);
    rejected({"mint", "--reasoning-effort", "extreme", "inspect"});
    rejected({"mint", "--reasoning-effort", "low", "--help"});
    rejected({"mint", "--show-thinking", "--version"});
    rejected({"mint", "--output-schema"});
    rejected({"mint", "--output-schema", ""});
    rejected({"mint", "--output-schema", "a.json", "--output-schema", "b.json", "inspect"});
    rejected({"mint", "--output-schema", "a.json", "--edit", "inspect"});
    rejected({"mint", "--output-schema", "a.json", "--shell", "inspect"});
    rejected({"mint", "--output-schema", "a.json", "--models"});

    const auto help = cli_help();
    const bool has_shell = help.find("mint --shell ") != std::string::npos;
    const bool has_edit = help.find("mint --edit ") != std::string::npos;
    for (const auto& hints : {format_checks({}), format_checks({"cargo test", "go test ./..."})}) {
        check((hints.find("--shell") != std::string::npos) == has_shell);
        check((hints.find("--verify") != std::string::npos) == has_shell);
    }
    if (has_shell) {
        check(parse({"mint", "--review"}).action == CliAction::Review && !parse({"mint", "--review"}).review_base);
        check(parse({"mint", "--review", "HEAD~1"}).review_base == "HEAD~1");
        check(parse({"mint", "--review", "preview"}).action == CliAction::ReviewPreview);
        check(parse({"mint", "--review", "preview", "main"}).review_base == "main");
        check(parse({"mint", "--json", "--stream", "--review"}).action == CliAction::Review);
        check(parse({"mint", "--shell", "--sandbox", "read-only", "inspect"}).sandbox == "read-only");
        check(parse({"mint", "--sandbox", "workspace-write", "--shell", "inspect"}).sandbox == "workspace-write");
        check(parse({"mint", "--shell", "--sandbox", "off", "inspect"}).sandbox == "off");
        check(parse({"mint", "--output-schema", "schema.json", "--review"}).action == CliAction::Review);

        const auto mcp = parse({"mint", "--mcp-server", "python3 srv.py", "--mcp-tool", "alpha",
                                "--mcp-tool", "beta_2", "inspect"});
        check(mcp.mcp_server == "python3 srv.py" && mcp.mcp_tools.size() == 2 &&
              mcp.mcp_tools[0] == "alpha" && mcp.mcp_tools[1] == "beta_2");
        rejected({"mint", "--mcp-server", "python3 srv.py", "inspect"});
        rejected({"mint", "--mcp-tool", "alpha", "inspect"});
        rejected({"mint", "--mcp-server", "a", "--mcp-server", "b", "--mcp-tool", "alpha", "inspect"});
        rejected({"mint", "--mcp-server", "a", "--mcp-tool", "alpha", "--mcp-tool", "alpha", "inspect"});
        rejected({"mint", "--mcp-server", "a", "--mcp-tool", "bad/name", "inspect"});
        rejected({"mint", "--mcp-server", "a", "--mcp-tool", "alpha", "--models"});

        check(parse({"mint", "--lsp-server", "clangd", "inspect"}).lsp_server == "clangd");
        rejected({"mint", "--lsp-server"});
        rejected({"mint", "--lsp-server", "a", "--lsp-server", "b", "inspect"});
        rejected({"mint", "--lsp-server", "clangd", "--models"});

        const auto hooked = parse({"mint", "--hook", "pre_turn=echo hi", "--hook", "pre_tool=true", "inspect"});
        check(hooked.hooks.size() == 2 && hooked.hooks.at("pre_turn") == "echo hi");
        rejected({"mint", "--hook"});
        rejected({"mint", "--hook", "invalid=true", "inspect"});
        rejected({"mint", "--hook", "pre_turn=", "inspect"});
        rejected({"mint", "--hook", "pre_turn=a", "--hook", "pre_turn=b", "inspect"});
        rejected({"mint", "--hook", "pre_turn=a", "--models"});
    } else {
        rejected({"mint", "--review"});
        rejected({"mint", "--review", "preview"});
        rejected({"mint", "--shell", "--sandbox", "read-only", "inspect"});
        rejected({"mint", "--mcp-server", "server", "--mcp-tool", "alpha", "inspect"});
        rejected({"mint", "--lsp-server", "server", "inspect"});
        rejected({"mint", "--hook", "pre_turn=true", "inspect"});
    }

    check(parse({"mint", "--skills"}).action == CliAction::Skills);
    const auto skilled = parse({"mint", "--skill", "one", "--skill", "two", "inspect"});
    check(skilled.skills.size() == 2 && skilled.skills[0] == "one" && skilled.skills[1] == "two");
    rejected({"mint", "--skill"});
    rejected({"mint", "--skill", "bad/name", "inspect"});
    rejected({"mint", "--skill", "one", "--skill", "one", "inspect"});
    rejected({"mint", "--skill", "a", "--skill", "b", "--skill", "c", "--skill", "d", "--skill", "e", "inspect"});
    rejected({"mint", "--skill", "one", "--models"});

    // Wave 4 flags: --attach, --mcp-url, --web, --serve.
    // 第四批参数：--attach、--mcp-url、--web、--serve。
    const auto attached = parse({"mint", "--attach", "a.png", "--attach", "b.pdf", "describe"});
    check(attached.attachments.size() == 2 && attached.attachments[0] == "a.png" && attached.attachments[1] == "b.pdf");
    rejected({"mint", "--attach"});
    rejected({"mint", "--attach", "1.png", "--attach", "2.png", "--attach", "3.png",
              "--attach", "4.png", "--attach", "5.png", "describe"});
    rejected({"mint", "--attach", "a.png", "--review"});
    rejected({"mint", "--attach", "a.png", "--serve"});
    rejected({"mint", "--attach", "a.png", "--resume", "s", "--continue"});
    rejected({"mint", "--attach", "a.png", "--help"});

    const auto http_mcp = parse({"mint", "--mcp-url", "https://example.com/mcp", "--mcp-tool", "lookup", "ask"});
    check(http_mcp.mcp_url == "https://example.com/mcp" && http_mcp.mcp_tools == std::vector<std::string>({"lookup"}));
    rejected({"mint", "--mcp-url", "https://example.com/mcp", "ask"});
    rejected({"mint", "--mcp-url", "https://a/mcp", "--mcp-url", "https://b/mcp", "--mcp-tool", "x", "ask"});
    rejected({"mint", "--mcp-url", "https://a/mcp", "--mcp-tool", "x", "--help"});
    if (has_shell) {
        rejected({"mint", "--mcp-server", "srv", "--mcp-url", "https://a/mcp", "--mcp-tool", "x", "ask"});
    }

    check(!parse({"mint"}).web && parse({"mint", "--web", "fetch"}).web);
    rejected({"mint", "--web", "--version"});

    check(parse({"mint", "--serve"}).action == CliAction::Serve);
    check(parse({"mint", "--serve", "--web", "--session", "svc"}).action == CliAction::Serve);
    rejected({"mint", "--serve", "prompt"});
    rejected({"mint", "--serve", "--json"});
    rejected({"mint", "--serve", "--stream"});
    if (has_edit) check(parse({"mint", "--serve", "--edit"}).action == CliAction::Serve);
    else rejected({"mint", "--serve", "--edit"});
    if (has_shell) {
        check(parse({"mint", "--serve", "--shell"}).action == CliAction::Serve);
        check(parse({"mint", "--serve", "--shell", "--sandbox", "workspace-write"}).action == CliAction::Serve);
    }
    rejected({"mint", "--serve", "--plan"});

    // Wave 6 flags: --permission-mode and --yes/-y.
    // 第六批参数：--permission-mode 与 --yes/-y。
    rejected({"mint", "--permission-mode", "yolo", "ask"});
    rejected({"mint", "--permission-mode", "rules", "inspect"});
    rejected({"mint", "--yes", "ask"});
    rejected({"mint", "--permission-mode", "ask", "--version"});
    if (has_edit) {
        const auto rules = parse({"mint", "--edit", "--permission-mode", "rules", "--json", "go"});
        check(rules.approval_mode() == PermissionMode::Rules && !rules.needs_approval_prompt());
        check(parse({"mint", "--edit", "--permission-mode", "ask", "go"}).permission_mode == "ask");
        check(parse({"mint", "--edit", "--permission-mode", "auto-edit", "--json", "go"}).permission_mode == "auto-edit");
        check(parse({"mint", "--serve", "--edit", "--permission-mode", "auto-edit"}).action == CliAction::Serve);
        rejected({"mint", "--edit", "--permission-mode", "bad", "go"});
        rejected({"mint", "--edit", "--permission-mode", "ask", "--yes", "go"});
        rejected({"mint", "--edit", "--yes", "-y", "go"});
    } else {
        rejected({"mint", "--json", "--edit", "--permission-mode", "auto-edit", "go"});
        rejected({"mint", "--serve", "--edit", "--yes"});
    }
    if (has_shell) {
        const auto rules = parse({"mint", "--json", "--permission-mode", "rules", "--shell", "--verify", "ctest",
                                  "--output-schema", "report.json", "test"});
        check(rules.verify == "ctest" && rules.approval_mode() == PermissionMode::Rules && !rules.needs_approval_prompt());
        rejected({"mint", "--shell", "--permission-mode", "rules", "--yes", "go"});
        check(parse({"mint", "--shell", "-y", "--output-schema", "s.json", "go"}).permission_mode == "yolo");
        rejected({"mint", "--shell", "--permission-mode", "auto-edit", "--json", "go"});
        check(parse({"mint", "--serve", "--shell", "--permission-mode", "auto-edit"}).action == CliAction::Serve);
    } else {
        rejected({"mint", "--shell", "--yes", "--json", "go"});
        rejected({"mint", "--serve", "--shell", "--yes"});
    }
    if (has_edit && has_shell) {
        check(parse({"mint", "--edit", "--shell", "--yes", "--json", "go"}).permission_mode == "yolo");
        check(parse({"mint", "--serve", "--edit", "--shell", "--yes"}).action == CliAction::Serve);
    }

    // Bare subcommand aliases at argv[1] and declarative option-group mutex checks.
    // argv[1] 位置的裸子命令别名以及声明式选项组互斥校验。
    check(parse({"mint", "doctor"}).action == CliAction::Doctor);
    check(parse({"mint", "doctor", "network", "--provider", "anthropic"}).action == CliAction::DoctorNetwork);
    check(parse({"mint", "models"}).action == CliAction::Models);
    check(parse({"mint", "sessions"}).action == CliAction::Sessions);
    check(parse({"mint", "skills"}).action == CliAction::Skills);
    check(parse({"mint", "--agents"}).action == CliAction::Agents);
    check(parse({"mint", "agents"}).action == CliAction::Agents);
    const auto agented = parse({"mint", "--agent", "reviewer", "inspect"});
    check(agented.agent == "reviewer" && agented.question == "inspect");
    check(parse({"mint", "--agent", "reviewer", "--plan"}).plan_only);
    check(parse({"mint", "--resume", "topic", "--agent", "reviewer"}).agent == "reviewer");
    check(parse({"mint", "--serve", "--agent", "reviewer"}).action == CliAction::Serve);
    if (has_shell) check(parse({"mint", "--review", "--agent", "reviewer"}).action == CliAction::Review);
    rejected({"mint", "--agents", "extra"});
    rejected({"mint", "agents", "--json"});
    rejected({"mint", "--agent"});
    rejected({"mint", "--agent", ""});
    rejected({"mint", "--agent", "bad/name", "inspect"});
    rejected({"mint", "--agent", "a", "--agent", "b", "inspect"});
    rejected({"mint", "--agent", "reviewer", "--agents"});
    rejected({"mint", "--agent", "reviewer", "--models"});
    if (has_shell) {
        const auto stop_hook = parse({"mint", "--hook", "stop=echo ok", "inspect"});
        check(stop_hook.hooks.at("stop") == "echo ok");
    }
    check(parse({"mint", "checks"}).action == CliAction::Checks);
    check(parse({"mint", "serve"}).action == CliAction::Serve);
    const auto sub_status = parse({"mint", "task-status", "--resume", "topic", "--json"});
    check(sub_status.action == CliAction::TaskStatus && sub_status.resume && sub_status.json);
    check(parse({"mint", "--", "models"}).question == "models");
    rejected({"mint", "sessions", "--json"});
    rejected({"mint", "skills", "extra"});
    rejected({"mint", "checks", "--web"});
    rejected({"mint", "models", "--version"});
    rejected({"mint", "serve", "prompt"});
    rejected({"mint", "task-status"});
    if (has_shell) {
        check(parse({"mint", "review"}).action == CliAction::Review);
        check(parse({"mint", "review", "main"}).review_base == "main");
        check(parse({"mint", "review", "preview"}).action == CliAction::ReviewPreview);
        check(parse({"mint", "review", "preview", "HEAD~2"}).review_base == "HEAD~2");
        rejected({"mint", "review", "--edit"});
        rejected({"mint", "review", "preview", "--json"});
    } else {
        rejected({"mint", "review"});
    }
}
