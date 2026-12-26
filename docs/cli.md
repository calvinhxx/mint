# Using the Mint CLI

[Quick start](../README.md) · [Architecture](architecture.md) · [Providers](providers.md) · [Workspace permissions](workspace.md)

Run `mint` from your project root. The working directory sets the root for file tools, the initial `AGENTS.md`, and session storage. Run `mint --help` to see the options compiled into your binary.

```sh
mint
mint "Which function validates a tool call?"
printf 'Explain this function\nint main() { return 0; }\n' | mint
mint --session review "Trace the request budget and keep a plan."
mint --resume review
mint --checks
mint --plan --session work "Propose a fix and identify the regression tests."
```

Without a question in a terminal, Mint opens an interactive chat; otherwise it reads arguments or up to 1 MiB from stdin (use `mint -- "-question"` if your prompt starts with a dash). Bare subcommand aliases are also accepted at `argv[1]`: `doctor [network]`, `models`, `review [preview] [BASE]`, `sessions`, `skills`, `agents`, `checks`, `serve`, and `task-status`. One-shot text output writes the final answer to stdout and progress or usage to stderr. Interactive answers stream by default on a terminal, and `/stream on` or `/stream off` toggles streaming for later questions.

## Parallel worker edits

Run `mint --edit --delegate-edit --session fix --shell --verify auto "Split implementation and tests between two workers."` to stage edits and check the combined result. Use a specific command instead of `auto` when the project has no detected check. Omitting `--shell --verify` leaves conflict, approval and file identity checks enabled, with no build or test command. Plain `--delegate` stays read-only even alongside `--edit`.

The parent has read and coordination tools. Each native worker can privately edit or create UTF-8 files. Adjacent independent delegations can run in parallel. Check `/tasks` for running workers. In editing mode, cancelling one worker rejects the whole submission, including sibling drafts. See [merge rules and limits](runtime.md#parallel-worker-edits) and [interrupted merges](sessions.md#interrupted-worker-merges).

## What leaves the machine

| Action | Effect |
| --- | --- |
| `--version`, `--instructions [PATH]`, `--skills`, `--agents`, `--sessions`, `--models`, `--doctor` | Local only. Invalid provider config can still make a local check fail. |
| `--doctor network` | Sends a [connection probe](providers.md#diagnostics-and-timeouts) with no API key. |
| `--list-models`, `/models list`, `/models refresh`, `/model` | May fetch the account catalog and public metadata. [Picking a model ID directly](providers.md#switching-models-in-chat) stays local. |
| `--sync-models` | Refreshes public model metadata without sending account credentials. |
| Questions, `--review`, or `/review` with changes | Sends selected history, instructions, file references, and tool outputs to the provider. `/review preview` stays local. |
| [Links in a prompt](#reading-links) | Reads public HTTPS links automatically by default. Model-selected destinations require approval. |
| [Web search](#web-search) | The main agent can submit a public query to Exa. Search results are excerpts, with no automatic visits to their links. |
| `/context compact` | May make one summary request in semantic mode. [Preview](context.md#manual-compaction) stays local. |
| [`--shell --verify CMD`](workspace.md#checking-a-task-before-completion) | Runs an approved check before accepting an answer; on failure, its output can go to the provider for one repair pass. |
| `--checks`, `/checks`, `/plan`, `/continue show` | Local inspection only. |
| [`/plan approve [--edit] [--shell]`](runtime.md#plan-mode), [`/continue`](sessions.md#continuing-an-interrupted-task) | Starts a new model turn under current permissions; optional flags enable edit/shell in interactive TTY chat. |
| `/jobs run CMD`, hooks, or configured servers | Launches [local processes](workspace.md#external-tools-and-hooks) with their own side effects. |

Press `Ctrl+C` during inference to cancel. Some system calls take a moment to unwind, partial output may stay on screen, and already-sent requests can still be billed. See [cancellation](providers.md#live-output-and-cancellation) and [reservations](context.md#token-and-cost-accounting).

## Reading links

Paste a public HTTPS URL into chat or run `mint "Summarize https://github.com/calvinhxx/Fluent-Qt"`. A GitHub repository root reads `HEAD/README.md` on `raw.githubusercontent.com` without cloning the repository or using credentials. Other URLs use ordinary page extraction. Put literal URLs in Markdown code spans to skip automatic retrieval. Code blocks, expanded file mentions, review diffs and previous messages do not trigger reads.

| Status | Links in the submitted prompt | Model-selected URLs |
| --- | --- | --- |
| `web=auto` (default) | Read before the first inference | Ask for each new destination |
| `web=ask` | Ask before reading | Ask for each new destination |
| `web=off` | Stop locally before inference | Tool unavailable |
| `web=on` (explicit `--web` only) | Read automatically | Read without prompting |

During approval, `y` allows a single read and `a` grants those exact URLs for the session. Changing the path or query requires a new grant. An automatic prompt read never creates a grant. Press Enter to decline. Declining a prompt link stops the question before inference. Declining a model request returns a tool error so the model can finish with existing evidence. Mint suppresses repeated prompts for the same rejected URL during that turn.

The status line shows the active mode and grant count. Use `/permissions` to check the policy source or `/permissions reset` to clear grants. Starting, resuming or forking a conversation also clears grants. The saved mode survives these operations. The launch override `--web` takes precedence over the saved mode for one process.

Piped input, `--json` and `--serve` treat the submitted prompt as direct input. In `auto` they read its links but withhold the model's web tool. In `ask` they reject link questions because there is no approval prompt. Choose `off` for untrusted input. The web policy covers built-in page reads. Model API connections, shell commands and external servers use their own settings.

Mint recognizes up to four distinct links per prompt. Each destination uses one tool slot and receives a share of a 16 KiB excerpt budget. The first inference includes the excerpts as untrusted user data and charges their input tokens normally. The excerpts stay out of saved conversation history, but the prompt URLs and the answer can be saved. Avoid pasting private links. URL input rejects embedded credentials and local addresses by default. Reads do not follow redirects.

## Web search

Ask a question such as `Find the latest QWidget reference and cite the official documentation.` The main model can call `web_search` when it needs current or missing external evidence. It can answer from the prompt, previously retrieved pages or local tools without a search. There is no separate model call to classify the task, generate keywords or summarize results.

Mint sends the query, a fixed search objective and the result count to [Exa's public MCP endpoint](https://exa.ai/mcp). It sends no model credentials, project files or history as separate fields. A model can include sensitive information in its proposed query. Inspect it before allowing the search. Exa offers keyless access with rate limits. A service failure produces a tool error without a fallback to another search provider.

In `auto` and `ask`, the terminal shows the proposed query and remaining allowance before any search request. Press `y` once, `a` to allow that exact query for the session, or Enter to decline. Search grants never authorize opening result URLs. Use `/permissions reset` to revoke session grants. For non-interactive use, `--web` explicitly authorizes both search and page reads without prompting. The model cannot search in `off` mode, plan mode or delegated workers.

Each search returns up to four public HTTPS links with short, untrusted excerpts sharing a 4 KiB cap. The model can cite those links and use `web_fetch` separately when a source needs more detail. Follow-up model requests include the tool output in their ordinary input and cost reservations. Use `/usage` or `/budget` for the last turn's search count and `/permissions` for the limit and grant counts.

Set `web.max_searches` in the user configuration or override it with `MINT_MAX_WEB_SEARCHES`. The default is two per question. Zero disables search while preserving the page-read policy. See [budget accounting](context.md#limits-per-question).

## User configuration

[User defaults](../src/adapters/providers/config/user_config.cpp) live in `$MINT_HOME/config.json` (default `~/.mint/config.json`). Override `MINT_HOME` with an absolute path; both `config.json` and `settings.json` must be regular, non-symlink JSON/JSONC files (supporting `//` line comments, `/* ... */` block comments, and trailing commas) under 64 KiB / 128 KiB respectively. Mint reads environment variables directly and ignores `.env`.

```json
{
  "provider": "openai",
  "web": {"mode": "auto", "max_searches": 2},
  "summary_mode": "local",
  "run_usd": "0.50",
  "max_steps": 6,
  "sandbox": "workspace-write"
}
```

Precedence runs from CLI flags to environment variables to `config.json` to built-in defaults. For [reasoning effort](providers.md#reasoning-effort), a saved per-model choice takes precedence over the environment fallback. The file is read once at startup, so restart Mint after editing it. Unknown keys, credentials, and permission grants like `edit` or `shell` are rejected.

Use strings for dollar amounts and integers for counts. Both `config.json` and environment variables enforce the same ranges, such as `1 to 64` for `max_steps` and `0 to 256` for `max_calls`.

| Purpose | Accepted keys |
| --- | --- |
| [Main route](providers.md#selecting-a-provider) | `provider`, `model`, `base_url`, `price_per_mtok` |
| [First worker](providers.md#configuring-subagents) | `subagent_provider`, `subagent_model`, `subagent_base_url`, `subagent_price_per_mtok` |
| [Limits](context.md#configuring-limits) | `max_steps`, `max_calls`, `max_parallel_reads`, `max_output_tokens`, `turn_input_tokens`, `turn_output_tokens`, `turn_usd`, `summary_usd`, `run_usd` |
| Behavior | [`reasoning_effort`](providers.md#reasoning-effort), `summary_mode` (`local` or `semantic`) and [`sandbox`](workspace.md#shell-commands-and-verification) |
| [Web access](#reading-links) | `web` with `mode` (`auto`, `ask` or `off`), `max_searches` (0 to 8), or both |

## Interactive input

### Full-screen chat

Run `mint --tui` for an alternate screen with the model, reasoning effort, active permission policy, last context estimate, input/output token counts, cache hit rate, run cost, attachment count, live command progress lines and queued work. Mint reserves the first two rows and anchors the prompt at the bottom. Interactive streaming output also highlights headings, code fences, inline `` `code` ``, `**bold**`, list bullets, and horizontal rules verbatim. The original screen returns on normal exit. The regular CLI remains the default.

Full-screen chat needs a Windows console with [virtual terminal processing](https://learn.microsoft.com/en-us/windows/console/console-virtual-terminal-sequences) or a color-capable POSIX terminal. Use at least 42 columns and 14 rows and keep all three standard streams attached to the terminal. `TERM=dumb`, a nonempty `NO_COLOR`, and unsupported screens fall back to regular chat. Run `mint --doctor` or `/doctor` to check full-screen and turn-control availability. Use regular mode with piped prompts, JSON and one-shot questions.

Use `/view compact` to fold successful calls, `/view tools` for the last turn's collapsible tool cards (showing `[R]`/`[W]`/`[X]` access badges, bounded argument previews, file paths and timings), or `/view full` to print each call. Compact mode is the default in full-screen chat. Approval prompts and failures stay visible. In a full-screen pager use the arrow keys, Page Up, Page Down, Home or End. Press Escape, Enter or `q` to return. The pager is available for help, history, tool details, prompt previews and checkpoint diffs.

Press `/` inside a pager to find literal text locally. Matching is case-sensitive and spans soft line wraps. Type up to 256 UTF-8 bytes, then press Enter to keep the highlighted match. `n` goes to the next match and `N` goes back. Escape cancels a query in progress or closes the pager. Search terms stay out of model requests and prompt history.

### Previewing a prompt

`/preview Explain @src/app/main.cpp:1-24` shows the local file expansion, attachment metadata, review notes, active skills, initial project guidance paths and the history limit. The text preview is capped at 32 KiB. Previewing does not run hooks, fetch links or call a provider. Actual context also depends on web policy, subsequent tool results and provider-specific compaction. `/preview` does not submit the question. Like other chat input, its command text can enter prompt history.

`/attach PATH` queues an image or PDF. Use `/attach clipboard` or `/paste` to attach an image from the system clipboard (PNG or 24/32-bit DIB on Windows; `wl-paste`, `xclip`, or `pngpaste` on POSIX). Use `/attach list` or `/attach clear` before sending. A local preparation error leaves the attachments available for correction. Starting a fresh conversation, a successful resume, a fork or a provider change drops pending attachments and review notes. Startup `--resume NAME --attach PATH` loads the session before applying its explicit attachment.

Use `mint --agent NAME` (or `/agents`, `/agent list`, `/agent use NAME`, `/agent off`) to inspect or select a [custom agent profile](workspace.md#external-tools-and-hooks). Use `/init [NOTES]` to analyze the repository and draft or update a root `AGENTS.md`, and `/commands` to list project/user custom slash commands from `.mint/commands/*.md`, `.agents/commands/*.md`, `.claude/commands/*.md`, and `$MINT_HOME/commands/*.md`. In interactive TTY chat outside plan mode, the model can also invoke `ask_user` (up to 3 concise clarification prompts per turn) when requirements cannot be determined from the workspace. Use `/disconnect PROVIDER keychain` to remove a credential from the system credential store immediately.

### Editing and history

In an interactive terminal, you can start typing while Mint opens the first prompt. Type `/ex`, press `Tab` to complete `/exit`, then press `Enter`. Use `/exp` and `Tab` for `/export`. Approval prompts discard queued input after showing the preview.

| Key | Behavior |
| --- | --- |
| `/`, then type | Filter [commands](../src/cli/output/help.cpp). Use `↑` and `↓` to pick, `Tab` to complete or show subcommands, `Esc` to close. |
| `Enter` | Completes a partial suggestion, or submits a finished command or prompt. |
| `Ctrl+O`, `Alt+Enter`, `Shift+Enter` | Insert a newline (a trailing backslash plus `Enter` also works in plain line mode). |
| `Ctrl+G`, `/edit [TEXT]` | Edit the current draft or next prompt in an external editor (`MINT_EDITOR`, `VISUAL`, `EDITOR`, falling back to `notepad.exe` on Windows). |
| `↑` and `↓` (menu closed) | Move across lines in the draft, then browse history. `Ctrl+P` and `Ctrl+N` jump straight to history; moving past the newest item restores your draft and cursor. |
| `Ctrl+C`, `Ctrl+D` | Discard the draft, or exit when the prompt is empty. |

The input editor and [model picker](providers.md#switching-models-in-chat) share the same [terminal adapter](../src/cli/terminal/terminal_input.cpp). Both need stdin and stderr on the same terminal with at least 42 columns and 9 rows (and on POSIX, a `TERM` value other than `dumb`). Otherwise Mint falls back to line input; `/doctor` prints the active mode.

POSIX bracketed paste keeps multiline text in one draft. Other terminals may submit each line separately. Keep slash commands on a single line. Press `Ctrl+R` or use `/recall [query]` to find a past entry. A selection returns to the editor for review. Line mode prints a match locally. Use [`/history`](sessions.md#saving-and-resuming-conversations) for completed exchanges.

The editor holds up to 500 entries and 2 MiB in memory. Starting a new conversation, resuming, or changing providers clears this in-memory list. Interactive prompts are also stored in plain text in `$MINT_HOME/history` (default `~/.mint/history`), shared across workspaces. The [history adapter](../src/adapters/session/prompt_history.cpp) merges concurrent appends under a lock and keeps up to 500 entries within 256 KiB. It skips `/connect`, exit commands and some common key formats. Keep secrets out of prompts. Pass `--no-history` to skip reading and writing this file, recent model IDs and reasoning preferences. Saved sessions are separate.

### Controlling a running turn

Use `/status` at the prompt for workspace, session, model, mode, last context usage and cumulative cost. A color terminal also shows a compact status line. Use `/config` and `/permissions` to check effective settings locally.

Submit a complete command while Mint is working in an interactive Windows console or POSIX terminal. In a Windows console with color output, the draft appears on the activity row in full-screen mode or beside the current output in regular chat. Press Backspace to edit, Escape to discard, or Enter to submit. Windows rejects submissions longer than 8,191 UTF-8 bytes. Approval prompts discard pending keystrokes and require a fresh response.

| Command | Effect |
| --- | --- |
| `/steer TEXT` | Redirect the current turn at the next safe boundary. Guidance is literal text, up to 4 KiB pending. Use `/queue` for file references. Prior actions remain in effect. |
| `/queue TEXT` | Queue up to eight follow-up prompts in order. Slash commands and shell shortcuts are rejected. Each prompt starts its own budgeted turn. |
| `/drop` | Clear pending prompts. |
| `/tasks` | Inspect this turn's numeric worker IDs, owners, states and recorded usage locally. |
| `/cancel ID` | Request cancellation of one running worker by its numeric ID. Siblings and the follow-up queue remain active. |
| `/pause`, `/go` | Pause before the next model request, tool batch, check or queued question, then resume. Work already in progress can finish. |
| `/cancel`, `Ctrl+C` | Request cancellation. Pending prompts are discarded. A request already sent can incur costs. |

Cancellation, failure or a proposal awaiting approval drops pending prompts. The queue lives in memory. For a persisted interrupted task, see [continuation](sessions.md#continuing-an-interrupted-task).

For crash recovery across processes, enable [durable tasks](sessions.md#durable-tasks) at launch. Run `mint --resume NAME --task-status --json` from a second terminal to inspect the latest saved progress without loading a provider or revealing worker reports.

## JSONL and output validation

```sh
mint --json --stream "Explain @src/app/main.cpp:1-24"
mint --json --output-schema result.schema.json "Return the module name as JSON."
```

These flags work with a single prompt, piped input, or a Git review. `--stream` requires `--json`. For a normal question, `--json` and `--output-schema` require enabled write capabilities to run without prompts. Use [`--permission-mode rules`](workspace.md#non-interactive-rules) for exact allowed files and commands. `--permission-mode auto-edit` covers file edits only. `--permission-mode yolo` also approves shell commands when enabled. Deny rules remain in force. Use [server approval requests](protocol.md) for per-action decisions in a client. File references inline [workspace text](workspace.md#file-references) into the prompt.

[JSONL output](../src/adapters/protocol/events.cpp) writes one JSON object per line with `schema_version: 1`. Runtime events track progress, optional `text_delta` lines hold streamed previews, and the closing `result` carries `status`, `answered`, `answer`, `error`, budget details, and run totals. Failures during setup emit an `error` line before any turn starts, so check both the exit code and the final record.

A retry emits `inference_retry` with `step`, `next_attempt`, `http_status` (zero for a transport failure) and `delay_ms`. Retries are attempts within one model request. Use `/trace` to inspect them locally.

For multiple turns in one process, run [`mint --serve`](protocol.md). The server accepts flat JSONL v1 or JSON-RPC 2.0 envelopes on stdin and supports capability negotiation, `agents/list`, approval requests, queued questions, live status and targeted cancellation.

For a named or automatically named turn, use `result.session` with `--resume` to select that session even when several tasks ran concurrently. A confirmed save adds `saved_revision`. A paused task can remain in memory after a save failure. Check the [persistence and file fields](protocol.md#turn-results) before resuming or retrying.

[Schema validation](../src/adapters/providers/output_schema.cpp) reads a local schema file up to 64 KiB, includes it in the instructions, and checks the answer before committing history or the plan. Mint can request one corrected JSON answer within the remaining budget. Format repair does not consume the independent verification retry. On a persistent mismatch, `turn_finished` and `result` fail, the process exits with code 1, and previous history stays untouched (the model call still counts against budget, and streamed deltas are only previews).

## Execution traces

Pass `mint --trace "Find the budget checks"` to print the [timeline](../src/cli/output/trace.cpp) to stderr. In chat, `/trace`, `/trace list`, and `/trace 3` replay recorded turns locally, and `/trace clear` drops them. Opening a session, clearing history, or exiting clears traces too.

The [recorder](../src/engine/runtime/execution_trace.cpp) keeps the last six finished turns (including cancelled and failed ones) and up to 1,024 events per turn. When full, the last slot holds the closing status and budget and `omitted` counts dropped events. Rows are sorted by elapsed time, then delivery order. Parallel durations overlap, tool timings include approval waits, and reused calls show no handler time.

Budget rows display deltas and running estimates rounded up to a microdollar. Check [`/usage` and `/budget`](context.md#limits-per-question) to separate confirmed usage from reservations. Trace events leave out prompts, paths, and tool arguments, though normal terminal progress lines can still mention paths.

## Logging

The [logging backend](../src/infra/logging/log.cpp) manages its own sinks and stays off when neither variable below is set.

| Setting | Destination |
| --- | --- |
| `SPDLOG_LEVEL` only | stderr at `trace`, `debug`, `info`, `warn`, `error`, `critical`, or `off` |
| `SPDLOG_FILE` only | Rotating file at `info` (creates parent directories as needed) |
| Both | Rotating file at the requested level |

File rotation keeps a 5 MiB active file plus two backups. Records at `info` and above flush right away, and the shutdown guard in [main.cpp](../src/app/main.cpp) flushes buffered logs on exit. The [event bridge](../src/cli/output/log_bridge.cpp) logs status, counts, and timings without prompts, answers, file contents, credentials, session names, or tool arguments. A [host isolation test](../tests/unit/infra/logging/logging_host_test.cpp) confirms Mint never mutates a host logger.

## Application and CLI

```mermaid
flowchart TD
    A[Application] --> B[Read CLI input]
    B --> C{Input}
    C -->|Invalid| D[Report error]
    C -->|Clean review| E[Return local result]
    C -->|Chat or prompt| F[Connect requested tools]
    F --> G{Mode}
    G -->|One shot| H[Run turn]
    G -->|Interactive| I[Read prompt]
    I -->|Question| H
    I -->|Slash command| J[Dispatch command]
    J -->|Review with changes| H
    J -->|Local result| I
```

[Input preparation](../src/cli/invocation.cpp) rejects empty prompts and bad revisions before starting any tool servers, and a clean review exits with zero model calls. The [dispatcher](../src/cli/commands/dispatch.cpp) routes slash commands while [turn.cpp](../src/cli/turn.cpp) drives both text and JSON output through the same runtime. See [CLI integration tests](../tests/integration/cli) and [terminal unit tests](../tests/unit/cli).
