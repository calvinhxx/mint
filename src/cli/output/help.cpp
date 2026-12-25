#include "cli/cli_options.h"
#include "build_info.h"
#include "slash_commands.h"

#include <algorithm>
#include <string_view>
#include <vector>

namespace mint {

std::string format_checks(const std::vector<std::string>& commands) {
    if (commands.empty()) {
        if constexpr (build::shell) return "No project checks detected. Pass --shell --verify COMMAND.\n";
        return "No project checks detected.\n";
    }
    std::string result = "Detected checks (not run):\n";
    for (const auto& command : commands) result += "  " + command + "\n";
    if (commands.size() > 1) {
        if constexpr (build::shell)
            result += "Multiple checks found. Use --shell --verify auto to choose a check.\n";
        else
            result += "Multiple checks found. Run the desired command in your terminal.\n";
    }
    return result;
}

std::string cli_help() {
    constexpr bool windows = std::string_view(build::system) == "Windows";
    std::string text = R"(Mint: coding assistant (read-only by default)

Usage
  mint                            Start an interactive chat
  mint --tui                      Full-screen chat on Windows or POSIX (42 columns, 14 rows)
  mint "question"                 Ask once in the current directory
  command | mint                  Read one prompt from stdin (up to 1 MiB)
  mint -- "-question"             Treat remaining args as the prompt
  mint --help, -h                 Show this help
  mint --version, -V              Show version and target architecture
  mint --cwd PATH, -C PATH        Run against another workspace directory

Modes and permissions
  mint --plan [question]          Research read-only and wait for /plan approve
  mint --checks                   List detected check commands without running them
)";
    if constexpr (build::edit)
        text += "  mint --edit [question]          Enable file changes with approval rules\n"
                "  mint --edit --delegate-edit     Stage parallel worker edits privately and merge on submission\n"
                "                                  Conflicts or declined approvals stop the entire merge.\n";
    if constexpr (build::shell) {
        text += windows ? "  mint --shell [question]         Enable Windows PowerShell commands with approval rules\n"
                        : "  mint --shell [question]         Enable /bin/sh commands with approval rules\n";
    }
    if constexpr (build::edit && build::shell)
        text += "  mint --edit --shell [question]  Enable approved edits and shell commands\n";
    if constexpr (build::edit || build::shell)
        text += "  mint --permission-mode MODE     ask (default), auto-edit, rules or yolo (deny rules take priority)\n"
                "                                  Rules mode denies unmatched built-in edits, commands and jobs.\n"
                "                                  Use exact paths in allow_edits and full commands in allow_commands.\n"
                "                                  Configure process isolation separately.\n"
                "  mint --yes, -y                  Shorthand for --permission-mode yolo\n";
    if constexpr (build::shell) {
        text += "  mint --worktree NAME            Create a sibling checkout from HEAD on a new mint/NAME branch\n";
        text += windows ? "  mint --shell --sandbox MODE     Only off is available on Windows. Commands run with your permissions.\n"
                        : "  mint --shell --sandbox MODE     Choose off, workspace-write or read-only\n";
        text += "  mint --shell --verify CMD       Run an approved check before accepting (1 repair max)\n"
                "                                  With --delegate-edit, failure rolls back the merge without repair.\n"
                "  mint --shell --verify auto      Use a detected check or choose from the list\n";
    }
    text += R"(  mint --delegate [question]      Allow read-only subagents per turn (MINT_MAX_SUBAGENTS, up to 8)
  mint --parallel-subagents       Run adjacent subagent calls concurrently (up to MINT_MAX_SUBAGENTS)

Models and providers
  mint --provider NAME            openai (default), openai-compatible, openai-chat, ollama, anthropic or google
  mint --model NAME               Override the main model
  mint --reasoning-effort LEVEL   Override effort for the initial model (supported levels vary)
                                  default, off, minimal, low, medium, high, xhigh, max
  mint --show-thinking            Stream reasoning summaries to stderr (or JSONL thinking_delta)
  mint --subagent-provider NAME   Child provider (with --delegate)
  mint --subagent-model NAME      Child model (with --delegate)
  mint --subagent2-provider NAME  Second child provider (with --parallel-subagents)
  mint --subagent2-model NAME     Second child model (with --parallel-subagents)
  mint --models                   Check routes and rates offline
  mint --list-models              List account models with prices and capabilities
  mint --sync-models              Refresh public Models.dev metadata (no API key)
  mint --doctor                   Check build, terminal and provider config offline
  mint --doctor network           Probe main endpoint with HEAD (no API key)

Sessions and context
  mint --auto-session [question]  Autosave under a generated name in plaintext
  mint --durable [question]       Save recovery points and worker reports locally in plaintext
                                  Generates a session name unless you select one. No attachments or schema.
  mint --resume-last [question]   Resume the latest chat for this workspace and endpoint
  mint --no-history               Keep prompt history, recent models and efforts in memory only
  mint --session NAME [question]  Autosave chat and checkpoints locally
  mint --resume NAME [question]   Load a saved session and its checkpoints
  mint --resume NAME --continue   Continue an interrupted task from a saved session
                                  Add --delegate to reuse worker reports or request new workers.
  mint --resume NAME --task-status [--json]
                                  Inspect saved task and worker progress offline without showing content
  mint --sessions                 List saved sessions for this directory
  mint --instructions [PATH]      Inspect the AGENTS.md chain offline
  mint --scope PATH               Preload AGENTS.md rules for a relative path
  mint --no-project-instructions  Start without automatic AGENTS.md loading
  mint --summary MODE             Compaction summary mode: local (default) or semantic
  mint --trace [question]         Print turn timeline to stderr

Extensions and automation
  mint --skills                   List discovered project and user skills offline
  mint --skill NAME               Activate a skill (up to 4, repeatable)
  mint --agents, mint agents      List discovered custom agent profiles offline
  mint --agent NAME               Start with a named custom agent profile
  mint --trust-project            Enable servers, hooks and allow rules from .mint/settings.json
  mint --json [question]          Emit JSONL events and final result on stdout
  mint --json --stream [question] Also emit text_delta events while streaming
  mint --serve                    Run JSONL on stdin/stdout with status, cancellation and approval RPCs
  mint --attach PATH              Attach image/PDF (png,jpg,webp,gif,pdf; max 4, 4 MiB each)
  mint --web                      Allow public page reads and Exa searches without prompting
                                  Default auto reads prompt links and asks for model URLs and queries.
                                  Set web.mode and web.max_searches in config.json.
  mint --mcp-url URL --mcp-tool NAME  Connect a read-only Streamable HTTP MCP tool (repeatable)
  mint --output-schema PATH       Validate final answer against a local JSON Schema
)";
    if constexpr (build::shell)
        text += "  mint --review [preview] [BASE]  Review local Git changes (preview stays offline)\n"
                "  mint --mcp-server CMD --mcp-tool NAME  Connect a read-only stdio MCP tool (repeatable)\n"
                "  mint --lsp-server CMD           Connect a read-only stdio LSP server\n"
                "  mint --hook EVENT=CMD           Hook for pre_turn, post_turn, pre_tool, post_tool or stop (repeatable)\n";
    text += "\nInteractive input\n";
    if constexpr (build::shell)
        text += "  !CMD             Run an approved local command without sending to the model (needs --shell)\n";
    text += R"(  /steer TEXT      Redirect the current task at the next safe boundary (plain text only)
  /queue TEXT      Queue a follow-up while working (up to 8)
  /drop            Clear pending follow-ups while working
  /pause  /go      Pause before the next action or resume a paused turn
  /tasks           List this turn's worker IDs, owners, states and recorded usage
  /cancel ID       Request cancellation of one running worker by numeric ID
  /cancel          Stop the active turn and clear queued prompts
  /                Filter commands
  ↑↓               Pick suggestion, move between lines or browse history
  Tab / Esc        Complete or open subcommands / close menu
  Enter            Complete partial suggestion, otherwise submit
  Ctrl+O           Newline (also Alt+Enter, Shift+Enter or trailing \ + Enter)
  Ctrl+G           Edit the current draft in an external editor ($VISUAL / $EDITOR)
  Ctrl+R           Search input history and edit the selection
  Ctrl+P / Ctrl+N  Previous or next input history entry
  Ctrl+C           Clear draft or cancel active turn
  Ctrl+D           Exit on empty prompt

Chat commands
)";
    const auto append = [&](std::string_view usage, std::string_view description) {
        text += "  ";
        text += usage;
        text.append(usage.size() < 17 ? 17 - usage.size() : 1, ' ');
        text += description;
        text += '\n';
    };
    for (const auto& command : slash_commands()) {
        std::string usage(command.name);
        if (!command.argument.empty()) {
            usage += ' ';
            usage += command.argument;
        }
        if (command.name == "/trace" || command.name == "/diff" || command.name == "/undo") usage += " [ID]";
        if (command.name == "/recall") usage += " [QUERY]";
        if (command.name == "/connect" || command.name == "/models list" || command.name == "/models refresh")
            usage += " [PROVIDER]";
        if (command.name == "/undo") usage += " [--skip-conflicts]";
        if (command.name == "/diff" || command.name == "/undo") usage += " [--] [PATH ...]";
        append(usage, command.description);
        if (command.name == "/connect")
            append("/connect PROVIDER keychain", "Save a key using a hidden prompt (official endpoints)");
        if (command.name == "/timeline")
            append("/timeline fork N NAME", "Fork chat through a retained turn, keeping the current checkpoint stack");
        if (command.name == "/undo") {
            append("/undo [ID] --hunk N[,N...] [--] PATH", "Undo hunk numbers from /diff [ID] PATH (e.g. 1,3)");
            append("/undo [ID] --hunks [--] PATH", "Undo remaining non-overlapping hunks");
            append("  --skip-conflicts", "Skip changed files and newer checkpoint conflicts");
            append("  PATH", "Exact relative path; quote spaces, use -- for leading - or digits");
        }
        if (command.name == "/model") {
            append(usage + " NAME", "Switch directly on the same endpoint");
            append("/model PROVIDER:NAME", "Start a fresh chat on another provider (omit NAME to pick)");
        }
    }
    text += R"(
Environment
  MINT_PROVIDER             Main provider (openai, openai-compatible, openai-chat, ollama, anthropic or google)
  OPENAI_API_KEY            Key for OpenAI Responses
  OPENAI_MODEL              Model name (default gpt-5.4-mini)
  OPENAI_BASE_URL           API base URL (default https://api.openai.com/v1)
  MINT_COMPAT_BASE_URL      Responses gateway base URL (usually ends in /v1)
  MINT_COMPAT_MODEL         Model name for openai-compatible
  MINT_COMPAT_API_KEY       Separate key for a paid Responses gateway
  MINT_CHAT_BASE_URL        Chat Completions base URL (usually ends in /v1)
  MINT_CHAT_MODEL           Model name for openai-chat
  MINT_CHAT_API_KEY         Separate key for a paid Chat Completions gateway
  OLLAMA_MODEL              Model name for local Ollama
  OLLAMA_BASE_URL           Ollama OpenAI-compatible URL (default http://127.0.0.1:11434/v1)
  ANTHROPIC_API_KEY         Key for Anthropic Messages
  ANTHROPIC_MODEL           Model name (default claude-sonnet-5-5)
  ANTHROPIC_BASE_URL        API root (default https://api.anthropic.com)
  GEMINI_API_KEY            Key for Google Gemini
  GEMINI_MODEL              Model name (default gemini-3.1-flash-lite)
  GEMINI_BASE_URL           API root (default https://generativelanguage.googleapis.com/v1beta)
  MINT_SUBAGENT_PROVIDER    Child provider (defaults to main)
  MINT_SUBAGENT_MODEL       Child model (inherits main on same provider)
  MINT_SUBAGENT_BASE_URL    Child API base URL override
  MINT_SUBAGENT_API_KEY     Separate key for a paid child endpoint override
  MINT_SUBAGENT_PRICE_PER_MTOK  Child USD rates (input,cached,output[,write])
  MINT_SUBAGENT2_PROVIDER   Second child provider (defaults to first child)
  MINT_SUBAGENT2_MODEL      Second child model
  MINT_SUBAGENT2_BASE_URL   Second child API base URL override
  MINT_SUBAGENT2_API_KEY    Separate key for the second child
  MINT_SUBAGENT2_PRICE_PER_MTOK  USD rates for the second child
  MINT_HOME                 State directory (default ~/.mint; optional config.json and settings.json)
)";
    if constexpr (build::shell) {
        text += R"(  MINT_SHELL_SANDBOX        Default --sandbox mode (off)
  MINT_MCP_TIMEOUT_SECONDS  Timeout per stdio MCP request, 1 to 60 (15)
  MINT_LSP_TIMEOUT_SECONDS  Timeout per stdio LSP request, 1 to 60 (15)
  MINT_HOOK_TIMEOUT_SECONDS Timeout per lifecycle hook, 1 to 30 (5)
)";
    }
    text += R"(  MINT_MODELS_DEV           auto (default), off, or absolute path to local snapshot
  MINT_CONTEXT_TOKENS       Model window ceiling in tokens (1024 to 1000000000)
  MINT_CONTEXT_BYTES        Soft JSON size target per request (fallback 65536)
  MINT_MAX_OUTPUT_TOKENS    Output cap per request (4096)
  MINT_TURN_INPUT_TOKENS    Input cap per question (100000)
  MINT_TURN_OUTPUT_TOKENS   Output cap per question (8192)
  MINT_TURN_USD             Estimated cost cap per question (0.15)
  MINT_SUMMARY_USD          Extra cap per semantic summary (0.01; 0 disables)
  MINT_RUN_USD              Process-wide cost cap in USD (0 to 1000)
  MINT_MAX_RETRIES          HTTP retries before streaming, 0 to 5 (2)
  MINT_MAX_STEPS            Model requests per question (8)
  MINT_MAX_CALLS            Tool calls per question (16)
  MINT_MAX_WEB_SEARCHES     Exa searches per question, 0 to 8 (2). Zero disables search.
  MINT_MAX_PARALLEL_READS   Concurrent local reads, 1 to 8 (4)
  MINT_MAX_SUBAGENTS        Subagent limit per turn, 1 to 8 (2)
  MINT_REASONING_EFFORT     Fallback effort for models without a saved preference
  MINT_PRICE_PER_MTOK       USD per million tokens (input,cached,output[,write])
  SPDLOG_LEVEL              Log level (trace, debug, info, warn, error, critical, off)
  SPDLOG_FILE               Rotating log file path (5 MiB, 2 backups; default off)

Notes
  Use MINT_PRICE_PER_MTOK=0,0,0 only for free loopback endpoints (no API key sent).
  Prompts, applicable AGENTS.md (16 KiB each, 32 KiB total), files and command output go to providers.
  Noninteractive edits and shell require explicit auto-approval or --serve approval RPCs.
  Named sessions store history, summaries and plans in plaintext.
  Semantic mode allows one summary call (<= 512 output tokens) per auto compaction, within budget.
)";
    if constexpr (build::edit)
        text += "  Interactive edits use y for one change, f for this file, t for the turn or a for the session.\n";
    if constexpr (build::shell)
        text += "  Shell approvals use run for one command, t for the turn or a for the session.\n"
                "  Local ! commands keep separate grants. For !, t means once and a applies only to that exact local command.\n";
    if constexpr (build::edit || build::shell)
        text += "  Approved actions are not rolled back on failure or cancel.\n";
    text += R"(  Local estimates are not billing caps; unconfirmed holds stay in run totals until exit.
)";
    return text;
}

} // namespace mint（命名空间结束）
