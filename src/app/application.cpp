#include "application.h"
#include "permissions.h"
#include "tools.h"
#include "workspace_host.h"
#include "cli/console.h"
#include "cli/diagnostics.h"
#include "cli/display.h"
#include "cli/invocation.h"
#include "cli/json_events.h"
#include "cli/log_bridge.h"
#include "cli/web.h"
#include "logging/log.h"
#include "providers/model_registry.h"
#include "settings/env_config.h"
#include "settings/runtime_config.h"
#include "settings/settings.h"
#include "settings/user_config.h"
#include "runtime/agent_runtime.h"
#include "session/session_store.h"
#include "workspace/agents.h"
#include "workspace/project_instructions.h"
#include "workspace/skills.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <utility>

namespace mint::app {
namespace {
namespace fs = std::filesystem;
using console::print;

int diagnose(const ModelService& registry, const ModelRouter& models, bool network) {
    console::TurnInterrupt guard;
    const auto result = registry.diagnose(models, network, console::TurnInterrupt::cancelled);
    MINT_LOG_INFO(std::string("[cli] doctor network=") + (network ? "true" : "false") +
                  " ok=" + (result.ok ? "true" : "false"));
    print(stdout, format_models(models.routes()) + result.report);
    if (!network) print(stdout, "Offline only. Run mint --doctor network to check connectivity.\n");
    return result.ok ? 0 : 1;
}

std::string choose_verification(const Workspace& workspace, const Settings& settings) {
    const auto checks = workspace.verification_checks();
    if (checks.empty()) throw std::runtime_error(format_checks({}));
    if (!settings.verification.empty()) {
        const auto preferred = std::ranges::find(checks, settings.verification, &VerificationCheck::id);
        if (preferred == checks.end())
            throw std::runtime_error("Configured verification ID is unavailable. Pass --verify COMMAND or update settings.json.\n" +
                                     format_checks(verification_labels(checks)));
        print(stderr, "Verification  " + preferred->id +
                      (settings.project_verification ? "  (project settings.json)\n" : "  (user settings.json)\n"));
        return preferred->command;
    }
    if (checks.size() == 1) return checks.front().command;
    // Stdin belongs to the question in pipe mode. Never consume it as a menu selection.
    // 管道模式的标准输入是提问内容，不能将其作为菜单选项读取。
    if (!console::is_terminal(stdin) || !console::is_terminal(stderr)) {
        std::string ids;
        for (const auto& check : checks) ids += (ids.empty() ? "" : ", ") + check.id;
        throw std::runtime_error("Multiple verification checks found (" + ids +
                                 "). Set a verification ID in trusted settings.json or pass --verify COMMAND.");
    }
    const auto selected = console::choose_menu("Verification", verification_labels(checks), 0,
                                               "Choose a project check. Permission rules still apply.");
    if (!selected) throw std::runtime_error("Verification selection cancelled. Question not sent.");
    return checks[*selected].command;
}

int start_conversation(CliOptions cli, const fs::path& root, const UserConfig& defaults,
                       const Settings& settings, ModelService& registry, ModelRouter models,
                       ProjectSource project, std::optional<std::uint64_t> run_limit) {
    Workspace workspace(root);
    auto storage = std::make_unique<SessionStore>(root, models.session_scope());
    if (cli.resume_latest) {
        const auto recent = storage->recent(1);
        if (recent.empty()) throw std::runtime_error("No saved sessions for this workspace and endpoint.");
        cli.session = recent.front();
        cli.resume = true;
    } else if (cli.auto_session) {
        cli.session = automatic_session_name();
    }
    const bool configured_tools = !settings.mcp_servers.empty() || !settings.lsp_servers.empty() || !settings.hooks.empty();
    if (cli.continue_task && (cli.has_external_tools() || configured_tools || cli.output_schema)) {
        // Resolve the saved task's restrictions before connecting tools or installing hooks.
        // 连接工具或安装钩子之前，先确定已保存任务的权限限制。
        const auto saved = storage->open(cli.session);
        if (const auto& task = saved.session.paused()) {
            if (task->durable && cli.output_schema)
                throw std::runtime_error("Resume the durable task without --output-schema.");
            if (task->plan_only) {
                if (cli.has_external_tools())
                    throw std::runtime_error("Resume plan mode without external servers or command hooks.");
                cli.plan_only = true;
            }
        }
    }
    const RuntimeConfigInputs config_inputs{
        .sandbox = cli.sandbox,
        .web = cli.web,
        .summary_set = cli.summary_set,
        .semantic_summary = cli.semantic_summary,
        .delegate_edit = cli.delegate_edit,
        .delegation = cli.models.delegation,
        .verify_enabled = cli.verify.has_value(),
        .plan_only = cli.plan_only,
        .shell_supported = Workspace::capabilities().shell,
        .web_fetch_available = web_fetch_available(),
        .trust_project = cli.trust_project,
        .cli_skills = cli.skills,
        .cli_hooks = cli.hooks,
    };
    const auto resolved = resolve_runtime_config(config_inputs, defaults, settings);
    auto permissions = make_permissions(cli, resolved, settings);
    auto command_output_sink = std::make_shared<std::function<void(std::string_view)>>();
    permissions.approvals.on_command_output = [command_output_sink](std::string_view chunk) {
        if (*command_output_sink) (*command_output_sink)(chunk);
    };
    if (cli.verify == "auto") cli.verify = choose_verification(workspace, settings);
    const auto& approvals = permissions.approvals;
    auto config = agent_config(cli, resolved, approvals);
    if (cli.delegate_edit) config.worker_edits = worker_edits(workspace, approvals.edit);
    std::optional<OutputSchema> schema;
    if (cli.output_schema) {
        schema = load_output_schema(*cli.output_schema);
        config.instructions += "\n" + output_schema_instruction(*schema);
    }
    cli.skills = resolved.skills;
    // Validate local inputs before launching any external server.
    // 启动外部服务之前先校验本地输入。
    for (const auto& skill : cli.skills) static_cast<void>(load_skill(root, skill));
    if (cli.agent) static_cast<void>(load_agent_profile(root, *cli.agent));
    if (settings.project_skipped_privileged && !cli.json && cli.action != CliAction::Serve)
        print(stderr, "Project .mint/settings.json has servers, hooks, verification or allow rules (pass --trust-project to enable).\n");
    auto host = workspace_host(workspace, root, cli, approvals, resolved, std::move(schema));
    host.workspace.command_output_sink = std::move(command_output_sink);
    if (const auto level = parse_reasoning_effort(resolved.default_reasoning_effort))
        host.preferences.default_reasoning_effort = *level;
    host.permissions.web = std::move(permissions.web);
    host.permissions.permission_report = std::move(permissions.describe);
    host.permissions.permission_snapshot = std::move(permissions.snapshot);
    host.permissions.reset_permissions = std::move(permissions.reset);
    host.permissions.set_approval_prompter = std::move(permissions.set_approval_prompter);
    host.permissions.set_capability = std::move(permissions.set_capability);
    host.permissions.set_permission_mode = std::move(permissions.set_mode);
    host.permissions.capability_enabled = std::move(permissions.capability_enabled);
    host.permissions.configuration = format_configuration(resolved);
    auto input = read_conversation_input(cli, host);
    for (const auto& path : cli.attachments)
        input.attachments.push_back(host.workspace.load_attachment(path));
    const bool interactive = input.kind == ConversationInput::Kind::Chat;
    const bool serving = input.kind == ConversationInput::Kind::Serve;
    const bool clean = input.kind == ConversationInput::Kind::NoChanges;
    ToolSet tools;
    if (!clean) {
        tools = connect_tools(workspace, approvals, host.permissions.web, cli, settings, resolved, root);
    }
    host.extensions.list_mcp = [summary = std::move(tools.mcp_summary)] {
        return summary.empty() ? std::string("No MCP servers connected.\n") : summary;
    };
    host.extensions.list_lsp = [summary = std::move(tools.lsp_summary)] {
        return summary.empty() ? std::string("No LSP servers connected.\n") : summary;
    };
    auto checkpoints = interactive || !cli.session.empty() || cli.delegate_edit ? workspace.enable_checkpoints() : nullptr;
    AgentRuntime runtime(std::move(tools.registry), std::move(models), std::move(config),
                         std::move(storage), {}, run_limit, std::move(checkpoints));
    const auto log_subscription = runtime.subscribe(log_runtime_event);
    const auto grant_subscription = runtime.subscribe(
        [clear = std::move(permissions.end_turn), web = host.permissions.web, &runtime](const RuntimeEvent& event) {
            if (std::holds_alternative<TurnFinished>(event.data)) web->finish_turn();
            if (std::holds_alternative<TurnStarted>(event.data) || std::holds_alternative<TurnFinished>(event.data))
                clear();
            if (web->can_search() && std::holds_alternative<BudgetUpdated>(event.data))
                web->set_followup_room(runtime.models().has_followup_room());
        });
    const auto mode = serving ? "serve" : interactive ? "interactive" : cli.action == CliAction::Review ? "review" : "oneshot";
    const int code = run_conversation(runtime, registry, std::move(cli), std::move(project),
                                      std::move(host), std::move(input));
    MINT_LOG_INFO(std::string("[cli] exit mode=") + mode + " code=" + std::to_string(code));
    return code;
}

} // namespace（匿名命名空间）

int run(CliOptions cli) {
    log_startup(cli);
    fs::path root = cli.cwd ? fs::path(std::u8string(cli.cwd->begin(), cli.cwd->end())) : fs::path(".");
    if (cli.worktree) {
        if ((cli.question && cli.question->find_first_not_of(" \t\r\n") == std::string::npos) ||
            (!cli.question && (!console::is_terminal() || cli.json || cli.output_schema)))
            throw std::runtime_error("Use --worktree NAME with a prompt or interactive terminal.");
        console::TurnInterrupt guard;
        root = Workspace(root).create_worktree(*cli.worktree, console::TurnInterrupt::cancelled);
        const auto path = root.u8string();
        cli.cwd.emplace(path.begin(), path.end());
        print(stderr, "Created " + *cli.cwd + " from HEAD on mint/" + *cli.worktree +
                      ". Uncommitted changes stay in the original workspace.\n");
        // Child tool processes and relative paths must resolve inside the new checkout.
        // 让工具子进程和相对路径指向新的工作树。
        fs::current_path(root);
    }
    ProjectSource project{[root] { return make_project_resolver(root); }, cli.project_instructions, cli.scope.value_or(".")};
    // Local commands must not load credentials, configure providers or start tool servers.
    // 本地命令不加载密钥、不配置模型服务，也不启动工具服务。
    switch (cli.action) {
    case CliAction::Version: print(stdout, version_banner()); return 0;
    case CliAction::Help: print(stdout, cli_help()); return 0;
    case CliAction::Sessions: print(stdout, list_sessions(root)); return 0;
    case CliAction::TaskStatus: {
        // Inspect the saved index without acquiring a runtime or recovering interrupted edits.
        // 仅读取已保存的索引，不创建运行时，也不恢复中断的编辑。
        const auto state = SessionStore(root, {}).inspect(cli.session);
        const auto& task = state.session.paused();
        if (cli.json) write_json_line(stdout, format_task_status(state.name, state.revision, task ? &*task : nullptr));
        else print(stdout, format_task_progress(state));
        return 0;
    }
    case CliAction::Skills: print(stdout, list_skills(root, {})); return 0;
    case CliAction::Agents: print(stdout, list_agents(root, {})); return 0;
    case CliAction::Checks: print(stdout, format_checks(verification_labels(Workspace(root).verification_checks()))); return 0;
    case CliAction::Instructions: print(stdout, project.describe()); return 0;
    case CliAction::ReviewPreview: {
        console::TurnInterrupt guard;
        print(stdout, format_review_preview(review_snapshot(Workspace(root), cli.review_base.value_or(""),
                                                            console::TurnInterrupt::cancelled)));
        return 0;
    }
    default: break;
    }

    const bool doctor = cli.action == CliAction::Doctor || cli.action == CliAction::DoctorNetwork;
    if (doctor) print(stdout, cli_diagnostics());
    const auto defaults = cli.action == CliAction::SyncModels ? UserConfig{} : load_user_config();
    const auto settings = cli.action == CliAction::SyncModels ? Settings{} : load_settings(root, cli.trust_project);
    ModelRegistry registry(defaults);
    if (cli.action == CliAction::SyncModels || cli.action == CliAction::ListModels) {
        console::TurnInterrupt guard;
        if (cli.action == CliAction::SyncModels) {
            registry.sync(console::TurnInterrupt::cancelled);
            print(stdout, registry.status() + "\n");
        } else {
            print(stdout, format_catalog(registry.discover(cli.models.primary, false, console::TurnInterrupt::cancelled)));
        }
        return 0;
    }
    if (doctor) print(stdout, shell_diagnostics());
    if (doctor && defaults.loaded) print(stdout, "Config  loaded (~/.mint/config.json)\n");
    if (!cli.summary_set && defaults.summary_mode) cli.semantic_summary = *defaults.summary_mode == "semantic";
    const auto run_limit = run_limit_from_env(&defaults);
    auto model = registry.configure(cli.models);
    if (run_limit && (doctor || cli.action == CliAction::Models))
        print(stdout, format_run_usage({.limit_nano_usd = run_limit}));
    if (doctor) return diagnose(registry, model, cli.action == CliAction::DoctorNetwork);
    if (cli.action == CliAction::Models) {
        print(stdout, format_models(model.routes()));
        return 0;
    }
    return start_conversation(std::move(cli), root, defaults, settings, registry, std::move(model), std::move(project), run_limit);
}

} // namespace mint::app（命名空间结束）
