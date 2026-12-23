#include "cli/cli_options.h"
#include "cli/console.h"
#include "core/reasoning.h"
#include "build_info.h"

#include <algorithm>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint {
namespace {

bool valid_tool_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 48) return false;
    for (const char ch : name) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

void add_name(std::vector<std::string>& names, std::string name, const std::string& option) {
    if (!valid_tool_name(name)) throw std::runtime_error("Invalid " + option + " name.");
    if (std::ranges::find(names, name) != names.end()) throw std::runtime_error("Duplicate " + option + " name.");
    names.push_back(std::move(name));
}

void add_hook(CliOptions& cli, const std::string& spec) {
    const auto eq = spec.find('=');
    if (eq == spec.npos || eq == 0 || eq + 1 == spec.size())
        throw std::runtime_error("Expected --hook EVENT=CMD.");
    const auto event = spec.substr(0, eq);
    if (event != "pre_turn" && event != "post_turn" && event != "pre_tool" && event != "post_tool")
        throw std::runtime_error("Unknown hook event. Use pre_turn, post_turn, pre_tool or post_tool.");
    if (!cli.hooks.emplace(event, spec.substr(eq + 1)).second)
        throw std::runtime_error("Duplicate --hook for event: " + event);
}

void validate_options(const CliOptions& cli, bool has_question) {
    const bool runs_agent = cli.action == CliAction::Run || cli.action == CliAction::Review ||
                            cli.action == CliAction::Serve;
    const bool local_info = cli.action == CliAction::Help || cli.action == CliAction::Version ||
                            cli.action == CliAction::Sessions || cli.action == CliAction::Skills ||
                            cli.action == CliAction::Checks || cli.action == CliAction::Instructions ||
                            cli.action == CliAction::SyncModels;
    if (cli.tui && (cli.action != CliAction::Run || has_question || cli.json || cli.output_schema ||
                    cli.continue_task || !console::is_terminal()))
        throw std::runtime_error("Use --tui in an interactive terminal without a prompt.");
    if (cli.worktree && (cli.action != CliAction::Run || cli.trust_project || cli.resume || cli.resume_latest ||
                         cli.continue_task || cli.plan_only))
        throw std::runtime_error("Use --worktree NAME for a new task without --trust-project, --plan or --resume.");
    if (cli.no_history && cli.action != CliAction::Run)
        throw std::runtime_error("Use --no-history with a question or interactive chat.");
    if ((cli.auto_session || cli.resume_latest) && (!runs_agent || !cli.session.empty() ||
        (cli.auto_session && cli.resume_latest) || cli.continue_task))
        throw std::runtime_error("Use one of --session NAME, --resume NAME, --resume-last or --auto-session.");
    if (cli.permission_mode && !cli.editing && !cli.shell)
        throw std::runtime_error("--permission-mode requires --edit or --shell.");
    const std::string_view perm = cli.permission_mode ? std::string_view(*cli.permission_mode) : "ask";
    const bool auto_edit = perm == "auto-edit" || perm == "yolo";
    const bool auto_shell = perm == "yolo";
    const bool needs_edit_prompt = cli.editing && !auto_edit;
    const bool needs_shell_prompt = cli.shell && !auto_shell;
    if (local_info && (has_question || cli.editing || cli.shell || cli.permission_mode || cli.json || cli.plan_only ||
                       cli.resume || !cli.session.empty() || cli.verify || cli.sandbox ||
                       cli.output_schema || cli.mcp_server || cli.mcp_url || !cli.mcp_tools.empty() ||
                       !cli.attachments.empty() || cli.web ||
                       !cli.skills.empty() || cli.lsp_server || !cli.hooks.empty() || cli.trust_project ||
                       cli.reasoning_effort || cli.show_thinking))
        throw std::runtime_error("This command cannot be combined with prompt or runtime options.");
    if (cli.action == CliAction::Serve &&
        (has_question || cli.json || cli.stream || cli.plan_only || cli.continue_task || !cli.attachments.empty()))
        throw std::runtime_error("--serve cannot be combined with a prompt, --json, --stream, --plan, --continue or --attach.");
    if (!cli.attachments.empty() && (cli.action != CliAction::Run || cli.continue_task))
        throw std::runtime_error("--attach requires a question, stdin prompt or chat without --continue.");
    if (cli.web && !runs_agent)
        throw std::runtime_error("--web requires a question, chat, --review or --serve.");
    if (cli.reasoning_effort && !runs_agent)
        throw std::runtime_error("--reasoning-effort requires a question, chat or --review.");
    if (cli.show_thinking && !runs_agent)
        throw std::runtime_error("--show-thinking requires a question, chat or --review.");
    if (cli.trust_project && !runs_agent)
        throw std::runtime_error("--trust-project requires a question, chat or --review.");
    if (cli.plan_only && cli.action != CliAction::Run)
        throw std::runtime_error("--plan requires a question or chat.");
    if (cli.plan_only && (cli.mcp_server || cli.mcp_url || cli.lsp_server || !cli.hooks.empty()))
        throw std::runtime_error("Start plan mode without external servers or command hooks.");
    if (cli.continue_task && (!cli.resume || has_question || cli.plan_only || cli.action != CliAction::Run))
        throw std::runtime_error("Use --resume NAME --continue without a new prompt or --plan.");
    if (cli.verify && (!cli.shell || cli.action != CliAction::Run))
        throw std::runtime_error("--verify requires --shell with a question or chat.");
    if (cli.sandbox && (!cli.shell || (cli.action != CliAction::Run && cli.action != CliAction::Serve)))
        throw std::runtime_error("--sandbox requires --shell with a question, chat or --serve.");
    if (cli.summary_set && cli.action != CliAction::Run && cli.action != CliAction::Serve)
        throw std::runtime_error("--summary requires a question or chat.");
    if (cli.stream && !cli.json)
        throw std::runtime_error("--stream requires --json.");
    if (cli.json && !runs_agent)
        throw std::runtime_error("--json requires a question, stdin prompt or --review.");
    if ((cli.action == CliAction::Review || cli.action == CliAction::ReviewPreview) &&
        (has_question || cli.editing || cli.shell ||
         (cli.action == CliAction::ReviewPreview && !cli.session.empty())))
        throw std::runtime_error("Use --review [preview] [BASE] without a separate question, --edit or --shell.");
    if (cli.json && (needs_edit_prompt || needs_shell_prompt))
        throw std::runtime_error("--json cannot be combined with --edit or --shell unless --permission-mode auto-approves them.");
    if (cli.output_schema && (!runs_agent || needs_edit_prompt || needs_shell_prompt))
        throw std::runtime_error("--output-schema requires a question, stdin prompt or --review without promptable --edit or --shell.");
    if (cli.mcp_server && cli.mcp_url)
        throw std::runtime_error("Use either --mcp-server or --mcp-url, not both.");
    if ((cli.mcp_server || cli.mcp_url) && cli.mcp_tools.empty())
        throw std::runtime_error("--mcp-server/--mcp-url requires at least one --mcp-tool NAME.");
    if (!cli.mcp_tools.empty() && !cli.mcp_server && !cli.mcp_url)
        throw std::runtime_error("--mcp-tool requires --mcp-server CMD or --mcp-url URL.");
    if ((cli.mcp_server || cli.mcp_url) && !runs_agent)
        throw std::runtime_error("--mcp-server/--mcp-url requires a question, chat, --review or --serve.");
    if (!cli.skills.empty() && !runs_agent)
        throw std::runtime_error("--skill requires a question, chat or --review.");
    if (cli.lsp_server && !runs_agent)
        throw std::runtime_error("--lsp-server requires a question, chat or --review.");
    if (!cli.hooks.empty() && !runs_agent)
        throw std::runtime_error("--hook requires a question, chat or --review.");
    if (cli.scope && (!cli.project_instructions || cli.action != CliAction::Run))
        throw std::runtime_error("--scope requires a question or chat with project instructions enabled.");
    if (cli.action == CliAction::Models && (has_question || !cli.session.empty()))
        throw std::runtime_error("--models takes no question or session.");
    if (cli.action == CliAction::ListModels && (has_question || !cli.session.empty()))
        throw std::runtime_error("--list-models takes no question or session.");
    if ((cli.action == CliAction::Doctor || cli.action == CliAction::DoctorNetwork) &&
        (has_question || !cli.session.empty()))
        throw std::runtime_error("Use --doctor or --doctor network without a question or session.");
}

} // namespace（匿名命名空间）

CliOptions parse_cli_options(int argc, const CliChar* const argv[]) {
    CliOptions cli;
    if (argc == 3 && console::argument(argv[1]) == "--instructions") {
        cli.action = CliAction::Instructions;
        cli.scope = console::argument(argv[2]);
        if (cli.scope->empty() || cli.scope->starts_with('-'))
            throw std::runtime_error("Use --instructions [PATH].");
        return cli;
    }
    if (argc == 2) {
        const auto first = console::argument(argv[1]);
        if (first == "--help" || first == "-h") cli.action = CliAction::Help;
        if (first == "--version" || first == "-V") cli.action = CliAction::Version;
        if (first == "--instructions") cli.action = CliAction::Instructions;
        if (first == "--sessions") cli.action = CliAction::Sessions;
        if (first == "--skills") cli.action = CliAction::Skills;
        if (first == "--checks") cli.action = CliAction::Checks;
        if (first == "--sync-models") cli.action = CliAction::SyncModels;
        if (cli.action != CliAction::Run) return cli;
    }
    auto& models = cli.models;
    int start = 1;
    const auto take = [&](const char* message) {
        if (++start == argc) throw std::runtime_error(message);
        auto text = console::argument(argv[start]);
        if (text.empty()) throw std::runtime_error(message);
        return text;
    };
    for (; start < argc; ++start) {
        const auto option = console::argument(argv[start]);
        if (option == "--") {
            if (++start == argc) throw std::runtime_error("Missing question after --.");
            break;
        }
        if (!option.starts_with('-')) break;
        if (option == "--cwd" || option == "-C") {
            if (cli.cwd) throw std::runtime_error("Unknown or repeated option. Run 'mint --help' for usage.");
            cli.cwd = take("Expected --cwd PATH.");
        } else if (option == "--worktree" && !cli.worktree) {
            if constexpr (!build::shell) throw std::runtime_error("Git worktrees are unavailable in this build.");
            cli.worktree = take("Expected --worktree NAME.");
        } else if (option == "--trust-project" && !cli.trust_project) {
            cli.trust_project = true;
        } else if ((option == "--help" || option == "-h") && cli.action == CliAction::Run) {
            cli.action = CliAction::Help;
        } else if ((option == "--version" || option == "-V") && cli.action == CliAction::Run) {
            cli.action = CliAction::Version;
        } else if (option == "--sessions" && cli.action == CliAction::Run) {
            cli.action = CliAction::Sessions;
        } else if (option == "--skills" && cli.action == CliAction::Run) {
            cli.action = CliAction::Skills;
        } else if (option == "--checks" && cli.action == CliAction::Run) {
            cli.action = CliAction::Checks;
        } else if (option == "--sync-models" && cli.action == CliAction::Run) {
            cli.action = CliAction::SyncModels;
        } else if (option == "--instructions" && cli.action == CliAction::Run) {
            cli.action = CliAction::Instructions;
            if (start + 1 < argc && !console::argument(argv[start + 1]).starts_with('-')) {
                cli.scope = console::argument(argv[++start]);
                if (cli.scope->empty()) throw std::runtime_error("Use --instructions [PATH].");
            }
        } else if (option == "--plan" && !cli.plan_only) {
            cli.plan_only = true;
        } else if (option == "--resume-last" && !cli.resume_latest) {
            cli.resume_latest = true;
        } else if (option == "--auto-session" && !cli.auto_session) {
            cli.auto_session = true;
        } else if (option == "--tui" && !cli.tui) {
            cli.tui = true;
        } else if (option == "--no-history" && !cli.no_history) {
            cli.no_history = true;
        } else if (option == "--continue" && !cli.continue_task) {
            cli.continue_task = true;
        } else if (option == "--edit" && !cli.editing) {
            if constexpr (!build::edit) throw std::runtime_error("File edits are unavailable in this build.");
            cli.editing = true;
        } else if (option == "--shell" && !cli.shell) {
            if constexpr (!build::shell) throw std::runtime_error("Shell commands are unavailable in this build.");
            cli.shell = true;
        } else if (option == "--permission-mode" && !cli.permission_mode) {
            constexpr auto usage = "Expected --permission-mode ask, auto-edit or yolo.";
            cli.permission_mode = take(usage);
            if (*cli.permission_mode != "ask" && *cli.permission_mode != "auto-edit" &&
                *cli.permission_mode != "yolo")
                throw std::runtime_error(usage);
        } else if ((option == "--yes" || option == "-y") && !cli.permission_mode) {
            cli.permission_mode = "yolo";
        } else if (option == "--verify" && !cli.verify) {
            if constexpr (!build::shell) throw std::runtime_error("Shell commands are unavailable in this build.");
            cli.verify = take("Expected --verify COMMAND.");
        } else if (option == "--sandbox" && !cli.sandbox) {
            if constexpr (!build::shell) throw std::runtime_error("Shell commands are unavailable in this build.");
            constexpr auto usage = "Expected --sandbox off, workspace-write or read-only.";
            cli.sandbox = take(usage);
            if (*cli.sandbox != "off" && *cli.sandbox != "workspace-write" && *cli.sandbox != "read-only")
                throw std::runtime_error(usage);
        } else if (option == "--no-project-instructions" && cli.project_instructions) {
            cli.project_instructions = false;
        } else if (option == "--summary" && !cli.summary_set) {
            constexpr auto usage = "Expected --summary local or --summary semantic.";
            const auto mode = take(usage);
            if (mode != "local" && mode != "semantic") throw std::runtime_error(usage);
            cli.semantic_summary = mode == "semantic";
            cli.summary_set = true;
        } else if (option == "--scope" && !cli.scope) {
            cli.scope = take("Expected --scope PATH.");
            if (cli.scope->starts_with('-')) throw std::runtime_error("Expected --scope PATH.");
        } else if (option == "--trace" && !cli.trace) {
            cli.trace = true;
        } else if (option == "--json" && !cli.json) {
            cli.json = true;
        } else if (option == "--stream" && !cli.stream) {
            cli.stream = true;
        } else if (option == "--show-thinking" && !cli.show_thinking) {
            cli.show_thinking = true;
        } else if (option == "--reasoning-effort" && !cli.reasoning_effort) {
            constexpr auto usage = "Expected --reasoning-effort default, off, minimal, low, medium, high, xhigh or max.";
            cli.reasoning_effort = take(usage);
            if (!parse_reasoning_effort(*cli.reasoning_effort)) throw std::runtime_error(usage);
        } else if (option == "--output-schema" && !cli.output_schema) {
            cli.output_schema = take("Expected --output-schema PATH.");
        } else if (option == "--attach") {
            cli.attachments.push_back(take("Expected --attach PATH."));
            if (cli.attachments.size() > 4) throw std::runtime_error("At most 4 --attach flags are supported.");
        } else if (option == "--web" && !cli.web) {
            cli.web = true;
        } else if (option == "--serve" && cli.action == CliAction::Run) {
            cli.action = CliAction::Serve;
        } else if (option == "--mcp-server" && !cli.mcp_server) {
            if constexpr (!build::shell) throw std::runtime_error("MCP stdio servers are unavailable in this build.");
            cli.mcp_server = take("Expected --mcp-server CMD.");
        } else if (option == "--mcp-url" && !cli.mcp_url) {
            cli.mcp_url = take("Expected --mcp-url URL.");
        } else if (option == "--mcp-tool") {
            add_name(cli.mcp_tools, take("Expected --mcp-tool NAME."), option);
        } else if (option == "--skill") {
            add_name(cli.skills, take("Expected --skill NAME."), option);
            if (cli.skills.size() > 4) throw std::runtime_error("At most 4 --skill flags are supported.");
        } else if (option == "--lsp-server" && !cli.lsp_server) {
            if constexpr (!build::shell) throw std::runtime_error("LSP stdio servers are unavailable in this build.");
            cli.lsp_server = take("Expected --lsp-server CMD.");
        } else if (option == "--hook") {
            if constexpr (!build::shell) throw std::runtime_error("Lifecycle hooks are unavailable in this build.");
            add_hook(cli, take("Expected --hook EVENT=CMD."));
        } else if (option == "--review" && cli.action == CliAction::Run) {
            if constexpr (!build::shell) throw std::runtime_error("Git review is unavailable in this build.");
            if (start + 1 < argc && console::argument(argv[start + 1]) == "preview") {
                ++start;
                cli.action = CliAction::ReviewPreview;
            } else {
                cli.action = CliAction::Review;
            }
            if (start + 1 < argc && !console::argument(argv[start + 1]).starts_with('-')) {
                cli.review_base = console::argument(argv[++start]);
            }
        } else if (option == "--delegate" && !models.delegation) {
            models.delegation = true;
        } else if (option == "--parallel-subagents" && !models.parallel_subagents) {
            models.parallel_subagents = true;
        } else if (option == "--models" && cli.action == CliAction::Run) {
            cli.action = CliAction::Models;
        } else if (option == "--list-models" && cli.action == CliAction::Run) {
            cli.action = CliAction::ListModels;
        } else if (option == "--doctor" && cli.action == CliAction::Run) {
            cli.action = CliAction::Doctor;
            if (start + 1 < argc && console::argument(argv[start + 1]) == "network") {
                ++start;
                cli.action = CliAction::DoctorNetwork;
            }
        } else if (option == "--provider" || option == "--subagent-provider" || option == "--subagent2-provider") {
            auto& value = option == "--provider" ? models.primary.provider :
                          option == "--subagent-provider" ? models.children[0].provider : models.children[1].provider;
            if (value || ++start == argc) throw std::runtime_error("Expected one provider per option.");
            value = console::argument(argv[start]);
        } else if (option == "--model" || option == "--subagent-model" || option == "--subagent2-model") {
            auto& value = option == "--model" ? models.primary.model :
                          option == "--subagent-model" ? models.children[0].model : models.children[1].model;
            if (value || ++start == argc) throw std::runtime_error("Expected one model name per option.");
            value = console::argument(argv[start]);
        } else if ((option == "--session" || option == "--resume") && cli.session.empty()) {
            cli.resume = option == "--resume";
            cli.session = take("Specify a session name.");
        } else {
            throw std::runtime_error("Unknown or repeated option. Run 'mint --help' for usage.");
        }
    }
    validate_options(cli, start < argc);
    if (start < argc) {
        auto& question = cli.question.emplace();
        for (int i = start; i < argc; ++i) {
            if (i > start) question += ' ';
            question += console::argument(argv[i]);
        }
    }
    return cli;
}

} // namespace mint（命名空间结束）
