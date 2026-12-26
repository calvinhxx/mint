#include "cli/cli_options.h"
#include "cli/console.h"
#include "core/reasoning.h"
#include "build_info.h"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint {
namespace {

constexpr auto permission_usage = "Expected --permission-mode ask, auto-edit, rules or yolo.";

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
    if (event != "pre_turn" && event != "post_turn" && event != "pre_tool" &&
        event != "post_tool" && event != "stop")
        throw std::runtime_error("Unknown hook event. Use pre_turn, post_turn, pre_tool, post_tool or stop.");
    if (!cli.hooks.emplace(event, spec.substr(eq + 1)).second)
        throw std::runtime_error("Duplicate --hook for event: " + event);
}

// Bitmask categories enabling declarative per-action validation instead of long boolean chains.
// 位掩码分组，用于以声明式动作表替代冗长的布尔互斥校验。
enum class OptionGroup : std::uint64_t {
    None           = 0,
    Question       = 1ull << 0,
    SessionNew     = 1ull << 1,
    SessionResume  = 1ull << 2,
    Edit           = 1ull << 3,
    DelegateEdit   = 1ull << 4,
    Shell          = 1ull << 5,
    PermissionMode = 1ull << 6,
    Verify         = 1ull << 7,
    Sandbox        = 1ull << 8,
    Plan           = 1ull << 9,
    Continue       = 1ull << 10,
    Durable        = 1ull << 11,
    OutputSchema   = 1ull << 12,
    ExternalTools  = 1ull << 13,
    Skills         = 1ull << 14,
    Attachments    = 1ull << 15,
    Worktree       = 1ull << 16,
    Web            = 1ull << 17,
    TrustProject   = 1ull << 18,
    Trace          = 1ull << 19,
    Json           = 1ull << 20,
    Stream         = 1ull << 21,
    Reasoning      = 1ull << 22,
    Thinking       = 1ull << 23,
    Summary        = 1ull << 24,
    NoProjectRules = 1ull << 25,
    Scope          = 1ull << 26,
    Tui            = 1ull << 27,
    NoHistory      = 1ull << 28,
    Models         = 1ull << 29,
    Subagents      = 1ull << 30,
    Agent          = 1ull << 31,
};

constexpr std::uint64_t bit(OptionGroup group) noexcept {
    return static_cast<std::uint64_t>(group);
}

template <class... Groups>
constexpr std::uint64_t mask(Groups... groups) noexcept {
    return (std::uint64_t{0} | ... | bit(groups));
}

struct ActionSpec {
    CliAction action;
    std::uint64_t allowed;
    const char* error_message;
};

constexpr std::uint64_t all_groups = ~std::uint64_t{0};
constexpr std::uint64_t review_allowed = mask(
    OptionGroup::SessionNew, OptionGroup::SessionResume, OptionGroup::Web, OptionGroup::TrustProject,
    OptionGroup::Trace, OptionGroup::Json, OptionGroup::Stream, OptionGroup::Reasoning,
    OptionGroup::Thinking, OptionGroup::OutputSchema, OptionGroup::ExternalTools, OptionGroup::Skills,
    OptionGroup::Agent, OptionGroup::NoProjectRules, OptionGroup::Models, OptionGroup::Subagents);
constexpr std::uint64_t serve_allowed = mask(
    OptionGroup::SessionNew, OptionGroup::SessionResume, OptionGroup::Edit, OptionGroup::Shell,
    OptionGroup::PermissionMode, OptionGroup::Sandbox, OptionGroup::Web, OptionGroup::TrustProject,
    OptionGroup::Trace, OptionGroup::Reasoning, OptionGroup::Thinking, OptionGroup::Summary,
    OptionGroup::OutputSchema, OptionGroup::ExternalTools, OptionGroup::Skills, OptionGroup::Agent,
    OptionGroup::NoProjectRules, OptionGroup::Models, OptionGroup::Subagents);

constexpr ActionSpec action_specs[] = {
    {CliAction::Run, all_groups, ""},
    {CliAction::Review, review_allowed, "Use --review [BASE] without a separate question, --edit or --shell."},
    {CliAction::ReviewPreview, bit(OptionGroup::None), "Use --review preview [BASE] without runtime or prompt options."},
    {CliAction::Serve, serve_allowed, "--serve cannot be combined with a prompt, --json, --stream, --plan, --continue or --attach."},
    {CliAction::TaskStatus, mask(OptionGroup::SessionResume, OptionGroup::Json),
     "Use --resume NAME --task-status with optional --cwd PATH and --json."},
    {CliAction::Models, mask(OptionGroup::Models, OptionGroup::Subagents), "--models takes no question or session."},
    {CliAction::ListModels, mask(OptionGroup::Models), "--list-models takes no question or session."},
    {CliAction::Doctor, mask(OptionGroup::Models, OptionGroup::Subagents),
     "Use --doctor or --doctor network without a question or session."},
    {CliAction::DoctorNetwork, mask(OptionGroup::Models, OptionGroup::Subagents),
     "Use --doctor or --doctor network without a question or session."},
    {CliAction::Instructions, bit(OptionGroup::None),
     "This command cannot be combined with prompt or runtime options."},
    {CliAction::Help, bit(OptionGroup::None), "This command cannot be combined with prompt or runtime options."},
    {CliAction::Version, bit(OptionGroup::None), "This command cannot be combined with prompt or runtime options."},
    {CliAction::Sessions, bit(OptionGroup::None), "This command cannot be combined with prompt or runtime options."},
    {CliAction::Skills, bit(OptionGroup::None), "This command cannot be combined with prompt or runtime options."},
    {CliAction::Agents, bit(OptionGroup::None), "This command cannot be combined with prompt or runtime options."},
    {CliAction::Checks, bit(OptionGroup::None), "This command cannot be combined with prompt or runtime options."},
    {CliAction::SyncModels, bit(OptionGroup::None), "This command cannot be combined with prompt or runtime options."},
};

std::uint64_t used_option_groups(const CliOptions& cli, bool has_question) noexcept {
    const auto chosen = [](const ModelChoice& choice) { return choice.provider || choice.model; };
    std::uint64_t used = 0;
    const auto set = [&](bool active, OptionGroup group) {
        if (active) used |= bit(group);
    };
    set(has_question, OptionGroup::Question);
    set(cli.auto_session || cli.resume_latest || (!cli.resume && !cli.session.empty()), OptionGroup::SessionNew);
    set(cli.resume, OptionGroup::SessionResume);
    set(cli.editing, OptionGroup::Edit);
    set(cli.delegate_edit, OptionGroup::DelegateEdit);
    set(cli.shell, OptionGroup::Shell);
    set(cli.permission_mode.has_value(), OptionGroup::PermissionMode);
    set(cli.verify.has_value(), OptionGroup::Verify);
    set(cli.sandbox.has_value(), OptionGroup::Sandbox);
    set(cli.plan_only, OptionGroup::Plan);
    set(cli.continue_task, OptionGroup::Continue);
    set(cli.durable, OptionGroup::Durable);
    set(cli.output_schema.has_value(), OptionGroup::OutputSchema);
    set(cli.has_external_tools() || !cli.mcp_tools.empty(), OptionGroup::ExternalTools);
    set(!cli.skills.empty(), OptionGroup::Skills);
    set(cli.agent.has_value(), OptionGroup::Agent);
    set(!cli.attachments.empty(), OptionGroup::Attachments);
    set(cli.worktree.has_value(), OptionGroup::Worktree);
    set(cli.web, OptionGroup::Web);
    set(cli.trust_project, OptionGroup::TrustProject);
    set(cli.trace, OptionGroup::Trace);
    set(cli.json, OptionGroup::Json);
    set(cli.stream, OptionGroup::Stream);
    set(cli.reasoning_effort.has_value(), OptionGroup::Reasoning);
    set(cli.show_thinking, OptionGroup::Thinking);
    set(cli.summary_set, OptionGroup::Summary);
    set(!cli.project_instructions, OptionGroup::NoProjectRules);
    set(cli.scope.has_value(), OptionGroup::Scope);
    set(cli.tui, OptionGroup::Tui);
    set(cli.no_history, OptionGroup::NoHistory);
    set(chosen(cli.models.primary), OptionGroup::Models);
    set(cli.models.delegation || cli.models.parallel_subagents ||
            std::ranges::any_of(cli.models.children, chosen),
        OptionGroup::Subagents);
    return used;
}

const ActionSpec& spec_for(CliAction action) {
    const auto it = std::ranges::find(action_specs, action, &ActionSpec::action);
    if (it != std::end(action_specs)) return *it;
    return action_specs[0];
}

void validate_options(const CliOptions& cli, bool has_question) {
    const auto& spec = spec_for(cli.action);
    const auto used = used_option_groups(cli, has_question);
    if (used & ~spec.allowed) throw std::runtime_error(spec.error_message);

    if (cli.action == CliAction::TaskStatus && !cli.resume)
        throw std::runtime_error("Use --resume NAME --task-status with optional --cwd PATH and --json.");
    if (cli.delegate_edit && !cli.editing)
        throw std::runtime_error("Use --delegate-edit with --edit and a question, chat or --continue.");
    if (cli.durable && (cli.output_schema || !cli.attachments.empty()))
        throw std::runtime_error("Use --durable with a question, chat or --continue, without --attach or --output-schema.");
    if (cli.tui && (has_question || cli.json || cli.output_schema || cli.continue_task || !console::is_terminal()))
        throw std::runtime_error("Use --tui in an interactive terminal without a prompt.");
    if (cli.worktree && (cli.trust_project || cli.resume || cli.resume_latest ||
                         cli.continue_task || cli.plan_only))
        throw std::runtime_error("Use --worktree NAME for a new task without --trust-project, --plan or --resume.");
    if ((cli.auto_session || cli.resume_latest) &&
        (!cli.session.empty() || (cli.auto_session && cli.resume_latest) || cli.continue_task))
        throw std::runtime_error("Use one of --session NAME, --resume NAME, --resume-last or --auto-session.");
    if (cli.permission_mode && !cli.editing && !cli.shell)
        throw std::runtime_error("--permission-mode requires --edit or --shell.");
    const bool needs_prompt = cli.needs_approval_prompt();
    if (cli.plan_only && cli.has_external_tools())
        throw std::runtime_error("Start plan mode without external servers or command hooks.");
    if (cli.continue_task && (!cli.resume || has_question || cli.plan_only || !cli.attachments.empty()))
        throw std::runtime_error("Use --resume NAME --continue without a new prompt, --plan or --attach.");
    if (cli.verify && !cli.shell)
        throw std::runtime_error("--verify requires --shell with a question or chat.");
    if (cli.sandbox && !cli.shell)
        throw std::runtime_error("--sandbox requires --shell with a question, chat or --serve.");
    if (cli.stream && !cli.json)
        throw std::runtime_error("--stream requires --json.");
    if (cli.json && needs_prompt)
        throw std::runtime_error("--json requires a non-interactive permission mode for --edit or --shell. Try --permission-mode rules.");
    if (cli.output_schema && needs_prompt)
        throw std::runtime_error("--output-schema requires a question, stdin prompt or --review without promptable --edit or --shell.");
    if (cli.mcp_server && cli.mcp_url)
        throw std::runtime_error("Use either --mcp-server or --mcp-url, not both.");
    if ((cli.mcp_server || cli.mcp_url) && cli.mcp_tools.empty())
        throw std::runtime_error("--mcp-server/--mcp-url requires at least one --mcp-tool NAME.");
    if (!cli.mcp_tools.empty() && !cli.mcp_server && !cli.mcp_url)
        throw std::runtime_error("--mcp-tool requires --mcp-server CMD or --mcp-url URL.");
    if (cli.scope && !cli.project_instructions)
        throw std::runtime_error("--scope requires a question or chat with project instructions enabled.");
}

} // namespace（匿名命名空间）

PermissionMode CliOptions::approval_mode() const {
    if (!permission_mode || *permission_mode == "ask") return PermissionMode::Ask;
    if (*permission_mode == "auto-edit") return PermissionMode::AutoEdit;
    if (*permission_mode == "rules") return PermissionMode::Rules;
    if (*permission_mode == "yolo") return PermissionMode::Yolo;
    throw std::runtime_error(permission_usage);
}

bool CliOptions::needs_approval_prompt() const {
    const auto mode = approval_mode();
    return ((editing || shell) && mode == PermissionMode::Ask) || (shell && mode == PermissionMode::AutoEdit);
}

CliOptions parse_cli_options(int argc, const CliChar* const argv[]) {
    CliOptions cli;
    // Keep the offline target separate until the run-only --scope option has been validated.
    // 离线查看的目标路径单独保存，直到仅运行模式可用的 --scope 选项完成校验。
    std::optional<std::string> inspection_path;
    auto& models = cli.models;
    int start = 1;
    const auto take = [&](const char* message) {
        if (++start == argc) throw std::runtime_error(message);
        auto text = console::argument(argv[start]);
        if (text.empty()) throw std::runtime_error(message);
        return text;
    };
    // Accept bare subcommand aliases only at argv[1]; use "--" to pass one as a prompt.
    // 仅在 argv[1] 识别裸子命令别名；如需将同名单词作为提问传入，请使用 "--"。
    if (start < argc) {
        const auto first = console::argument(argv[start]);
        if (first == "doctor") {
            cli.action = CliAction::Doctor;
            if (start + 1 < argc && console::argument(argv[start + 1]) == "network") {
                ++start;
                cli.action = CliAction::DoctorNetwork;
            }
            ++start;
        } else if (first == "models") {
            cli.action = CliAction::Models;
            ++start;
        } else if (first == "review") {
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
            ++start;
        } else if (first == "sessions") {
            cli.action = CliAction::Sessions;
            ++start;
        } else if (first == "skills") {
            cli.action = CliAction::Skills;
            ++start;
        } else if (first == "agents") {
            cli.action = CliAction::Agents;
            ++start;
        } else if (first == "checks") {
            cli.action = CliAction::Checks;
            ++start;
        } else if (first == "serve") {
            cli.action = CliAction::Serve;
            ++start;
        } else if (first == "task-status") {
            cli.action = CliAction::TaskStatus;
            ++start;
        }
    }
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
        } else if (option == "--task-status" && cli.action == CliAction::Run) {
            cli.action = CliAction::TaskStatus;
        } else if (option == "--skills" && cli.action == CliAction::Run) {
            cli.action = CliAction::Skills;
        } else if (option == "--agents" && cli.action == CliAction::Run) {
            cli.action = CliAction::Agents;
        } else if (option == "--agent" && !cli.agent) {
            auto name = take("Expected --agent NAME.");
            if (!valid_tool_name(name)) throw std::runtime_error("Invalid --agent name.");
            cli.agent = std::move(name);
        } else if (option == "--checks" && cli.action == CliAction::Run) {
            cli.action = CliAction::Checks;
        } else if (option == "--sync-models" && cli.action == CliAction::Run) {
            cli.action = CliAction::SyncModels;
        } else if (option == "--instructions" && cli.action == CliAction::Run) {
            cli.action = CliAction::Instructions;
            if (start + 1 < argc && !console::argument(argv[start + 1]).starts_with('-'))
                inspection_path = take("Use --instructions [PATH].");
        } else if (option == "--plan" && !cli.plan_only) {
            cli.plan_only = true;
        } else if (option == "--resume-last" && !cli.resume_latest) {
            cli.resume_latest = true;
        } else if (option == "--auto-session" && !cli.auto_session) {
            cli.auto_session = true;
        } else if (option == "--durable" && !cli.durable) {
            cli.durable = true;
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
            cli.permission_mode = take(permission_usage);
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
        } else if (option == "--delegate-edit" && !cli.delegate_edit) {
            cli.delegate_edit = true;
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
    if (cli.delegate_edit) {
        cli.models.delegation = true;
        cli.models.parallel_subagents = true;
    }
    if (cli.durable && cli.session.empty() && !cli.resume_latest) cli.auto_session = true;
    validate_options(cli, start < argc);
    if (inspection_path) cli.scope = std::move(inspection_path);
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
