# Workspace tools and permissions

[Architecture](architecture.md) · [Project guidance](context.md#project-guidance-and-history-selection) · [Checkpoints and undo](sessions.md#file-checkpoints)

[Workspace](../src/adapters/workspace/workspace.cpp) holds the project root, edit history, background jobs, and captured output; the [application](../src/app/tools.cpp) registers tools for the current run. Run `mint --help` to see compiled capabilities. Saved conversations never authorize writes or commands.

## Reading files

Built-in file tools stay under the launch directory and reject parent traversal and symlinks. Directory discovery skips hidden entries. An explicit path may name an [allowed project file or directory](../src/engine/core/include/core/project_path.h), such as `.gitignore` or `.github/workflows/ci.yml`. The same list applies to project guidance, exact edit permission rules and checkpoint recovery. Paths such as `.env`, `.git/config` and `.mint/settings.json` remain blocked. File contents can be sent to the active provider. Narrow the path or read in pages when output is truncated.

- `list_files` returns up to 100 entries in one directory in name order, adding `[listing truncated]` if more exist.
- `find_files` searches recursively with an optional glob and limit (1 to 500, default 100). Both `find_files` and `search` respect ancestor and nested `.gitignore` rules.
- `search` scans up to 16,384 entries, 4 MiB per file, and 16 MiB total, sniffing the first 4 KiB of each file for binary bytes (oversized binary files are skipped quietly; oversized text files mark the result incomplete). Supports `output_mode` (`content`, `files_with_matches`, `count`), deterministic parallel scanning for 16+ files (up to 8 threads sharing the 16 MiB budget), and Boyer-Moore-Horspool literal matching. Explicit paths inside ignored build directories (`build`, `out`, `target`, `dist`) remain searchable while parent walks still skip them. Both sniffing and full reads count toward the cap; narrow the path if you see `[search truncated]`.
- `read_file` returns 100 lines by default (up to 200 lines and 16 KiB). Lines over 12 KiB show their line number and an omission marker so later lines remain readable, and `next_offset` marks where to continue.

All four read tools support [parallel scheduling](runtime.md#local-read-scheduling), argument-based reuse, and delegation, and trigger [project guidance](context.md#project-guidance-and-history-selection) along their requested paths.

### File references

```sh
mint "Explain @src/app/main.cpp:1-24 and identify the next function called."
```

The [mention parser](../src/adapters/workspace/context/mentions.cpp) expands `@path` references in your prompt before inference, with an optional line number or inclusive range up to 200 lines. Duplicate ranges collapse together, with limits of 8 references and 32 KiB total. Expanded text becomes part of the prompt and can appear in saved sessions.

In the interactive editor, type `@` to start the [path index](../src/adapters/workspace/files/path_index.cpp). Press Tab to complete a file name. For an extensionless file in the project root, completion inserts `@./LICENSE` or `@./Makefile` so plain names such as `@alice` stay literal.

The index loads on demand in the background and ranks paths before limiting suggestions to eight. It tracks up to 65,536 directory entries and reuses unchanged directories. The next completion after three seconds requests a refresh. While indexing, another keystroke or Tab updates the suggestions. A path is checked again when Mint expands the submitted prompt.

### Git review

```sh
mint --review preview
mint --review preview main
mint --review main
```

[Git review](../src/adapters/workspace/process/git_review.cpp) invokes Git directly in the open project directory with optional locks and terminal prompts off, reading bounded status and diff output without staging anything. Use `/review preview [BASE]` in chat for local output, or `/review [BASE]` to send a review prompt when there is a tracked diff. Invalid revisions fail before inference. This works in any build with process support, even without `--shell`.

Git diagnostics stay separate from status and patch data. The preview lists individual untracked paths within its output limit. Their file bodies are excluded from the Git diff. If only untracked names are available, the CLI and interactive review both finish locally without a model request. To inspect a particular new file, ask about its `@path` explicitly.

## File permissions and review

```sh
mint --edit --session review
```

On Windows, macOS and Linux, `--edit` enables `edit_file`, `apply_edits`, `create_file` (with optional `create_parents`), `delete_file` and `move_file`. `delete_file` and `move_file` require approval and explicitly fall outside file undo checkpoints. In interactive TTY chat sessions, `/permissions edit on|off`, `/permissions shell on|off`, and `/permissions mode ask|auto-edit|rules|yolo` toggle permissions live (rejected in one-shot, `--json`, `--serve`, or non-TTY runs); `/plan approve [--edit] [--shell]` can opt into capabilities when executing a plan. In the default approval mode, stdin and stderr must share an interactive terminal. The [Windows](../src/cli/terminal/console_windows.cpp) and [POSIX](../src/cli/terminal/console_posix.cpp) handlers discard queued input after displaying each preview. Press Enter to decline or enter `n REASON` to send concise feedback to the model. Use [server approvals](protocol.md#responding-to-approval-requests) for a client connected over pipes.

| Input | File changes | Foreground shell | Background jobs |
| --- | --- | --- | --- |
| `y` or `yes` | Once | Decline | Decline |
| `run` | Decline | Once | Once |
| `f` | This file in this session | Decline | Decline |
| `t` | All edits in this turn | This exact command in this turn | Decline |
| `a` or `always` | All edits in this session | This exact command in this session | This exact job command in this session |

For local `!COMMAND` shortcuts, `run` or `t` approves once. The `a` grant applies only to the same local shortcut. Model commands, local shortcuts and background jobs have independent temporary grants. The model cannot retrieve truncated `!` output with `read_spill`. Permanent command rules apply to all three.

`/permissions` reports launch flags, sandbox selection, rule counts by source and scope, and temporary grants. Use `/permissions reset` to revoke temporary grants. Turn grants expire on completion, failure or cancellation. Session grants reset when you start a new conversation, resume, fork or switch to a new provider. Mint never saves temporary grants to disk. Undo always requires separate confirmation.

`/config` adds active models, reasoning, summary mode, skill count, configuration sources, verification status and request limits. These local commands omit API keys, endpoint URLs, command text and paths from rules.

### Permission rules

Use `$MINT_HOME/settings.json` (default `~/.mint/settings.json`) for user settings or `.mint/settings.json` in the workspace for project settings. Both files are optional. This example approves one named file and denies a generated file.

```json
{
  "permissions": {
    "allow_edits": ["docs/guide.md"],
    "deny_edits": ["src/generated.cpp"],
    "deny_commands": ["git push"]
  }
}
```

Project allow rules, external servers, hooks and the verification preference require `--trust-project`. Project deny rules and skill names apply without this flag. Deny rules take precedence over configured allows and temporary grants. Rules never enable a disabled launch capability.

File rules (`allow_edits`, `deny_edits`) accept exact workspace-relative paths or globs (rejecting `.env`, `.git`, `.mint`, `..`, backslashes, and leading `/`). Deny rules apply across every mode; glob allow rules apply outside `--permission-mode rules`, which stays strictly exact. Command rules (`allow_commands`, `deny_commands`) match exact text or prefixes at word boundaries. `deny_commands` also scans quote-aware compound segments (`&&`, `||`, `;`, `|`, `&`, newlines) and command substitutions (`$(...)` and backticks) so chained commands cannot bypass deny rules. Outside `--permission-mode rules`, `allow_commands` allows an allow prefix extended with plain arguments as well as safe top-level chains (`&&`, `||`, `;`, newlines — rejecting pipes, redirections, background `&`, and substitutions) when every segment matches an allow rule. Command rules apply to foreground commands, verification and jobs. Keep allowed prefixes narrow. Rules cannot enforce the behavior of scripts or restrict writes made through a shell. Use the OS sandbox for process isolation.

### Non-interactive rules

With `--permission-mode rules`, an enabled built-in file edit or command must match a trusted allow entry exactly. Additional command arguments require their own entry. A matching deny rule still wins, including a command prefix denial. Unmatched actions are rejected without a terminal prompt or approval RPC.

For example, use a dedicated `$MINT_HOME/settings.json` containing the following rule for a trusted CMake project.

```json
{
  "permissions": {
    "allow_commands": ["cmake --build build && ctest --test-dir build --no-tests=error"]
  }
}
```

```sh
mint --json --shell --permission-mode rules \
  --verify "cmake --build build && ctest --test-dir build --no-tests=error" \
  "Check the current build and explain any failures."
```

The model can also request this exact command. Its build scripts and tests run with the selected shell sandbox policy. Rules also apply to background jobs and `apply_edits`. Web access, hooks and external servers have separate controls. A denied tool request can be followed by a normal answer. A denied required check prevents completion.

### Single-change approval flow

```mermaid
sequenceDiagram
    participant A as Agent
    participant W as Workspace
    participant F as File system
    participant U as Terminal
    A->>W: Validated edit_file or create_file
    W->>F: Inspect the path and capture a snapshot
    W->>W: Check text, match and preview limits
    W->>U: Show the full affected lines
    alt User declines
        U-->>W: No approval
        W-->>A: Tool error, no write
    else User approves once
        U-->>W: y or yes
        W->>F: Stage the replacement and recheck the target
        alt Target changed
            W-->>A: Conflict, discard staged file
        else Target unchanged
            W->>F: Publish this one change
            W-->>A: Success, invalidate cached reads
        end
    end
```

The [edit planner](../src/adapters/workspace/editing/edit.cpp) first looks for one exact, unique match (including overlaps; empty matches work only in empty files) and, when a non-`replace_all` edit misses exact matching, safely falls back to unique trailing-whitespace-normalized line matching or unique uniform space-indentation-delta matching (for 2+ non-blank space-indented lines, re-indenting the replacement automatically while rejecting ambiguous matches). It keeps LF or CRLF endings while rejecting mixed ones, caps existing-file replacement fragments at 64 KiB and 800 preview lines (`apply_edits` up to 32 hunks and 1,200 changed lines), and allows `create_file` up to 256 KiB and 4,000 lines (summarizing preview output beyond 600 lines). `create_file` requires a missing target and optionally creates missing workspace parent directories when `create_parents` is true.

The [Windows file layer](../src/adapters/workspace/editing/edit_file_windows.cpp) requires stable volume and [file IDs](https://learn.microsoft.com/en-us/windows/win32/api/winbase/ns-winbase-file_id_info). Use the exact file name and case, including all parent directories. It rejects reparse points, junctions, hard-linked and read-only files, device names and alternate data stream paths. Mint stages and flushes a sibling file, then rechecks the approved target. It uses [ReplaceFileW](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-replacefilew) with a sibling backup for replacements and a no-overwrite move for new files.

On Windows, Mint deletes the backup only after verifying the published bytes, staged file identity and original file ID. If replacement is interrupted or Mint reports uncertain publication, inspect the target and any `.mint-*.bak` (original) and `.mint-*.tmp` (staged) files in the same directory before proceeding. If another program prevents replacement, close its handle and review the current file before trying again.

The [POSIX file layer](../src/adapters/workspace/editing/edit_file.cpp) walks directories relative to pinned handles without following symlinks, stages the file alongside its target, and rechecks parent, identity, metadata, and bytes before publishing. New files start at mode `0600` using exclusive rename (falling back to no-overwrite link); replacements rename over the target and copy ordinary permission bits (ownership, ACLs, and extended attributes may change).

On some WSL2 9p mounts a renamed file is temporarily inaccessible through its staging handles. If that happens, Mint closes those handles and checks the reopened file against the staged identity, parent, metadata and exact bytes. An uncertain publication stops the turn. Inspect the file before requesting any further edits. A mounted drive may reject creation when it cannot enforce mode `0600`. Keep private session state on a filesystem that supports POSIX permissions.

Mint validates each file independently. Later failures and cancellations leave prior writes in place. Directory locks coordinate cooperating Mint instances, though an outside writer can still race the final rename or link. Use `--edit` only in trusted workspaces.

The [registry](../src/engine/tools/tool_registry.cpp) clears cached reads before running any write or command handler, even if it fails, so later reads see fresh bytes. Use [`/diff` and `/undo`](sessions.md#selective-undo) to inspect or reverse file-tool changes.

## Starting in a Git worktree

Run `mint --worktree fix --edit` from a Git project root to start in a sibling directory named `<repo>-mint-fix` on a new `mint/fix` branch. Mint checks out `HEAD` with Git hooks disabled for creation. Uncommitted changes stay in the original checkout. The new checkout has its own workspace identity, session list and project settings. Use a name of up to 48 ASCII letters, digits, hyphens or underscores without a leading hyphen.

This option creates files and a branch at startup even if a later setup step fails. It refuses existing paths and branches. It cannot be combined with `--trust-project`, `--plan` or resume options. Inspect the new project before enabling trusted settings. The checkout remains after exit. Use `git worktree list` to find it and `mint --cwd PATH` to return to it. Mint never automatically removes, commits or merges the checkout.

## Shell commands and verification

```sh
mint --shell --sandbox read-only "Inspect the current toolchain."
mint --edit --shell --sandbox workspace-write "Run the tests and propose a fix."
```

The default shell policy is `off`: commands run under your account with full access to secrets, network, and files outside the project, and their changes fall outside file checkpoints even alongside `--edit`. Review scripts, pipes, redirections, and substitutions before typing `run`; captured output goes to the model.

| Policy | Network | Filesystem writes |
| --- | --- | --- |
| `off` | Inherited access | Inherited access |
| `workspace-write` | Restricted | Project tree and required device output |
| `read-only` | Restricted | Ordinary file writes blocked |

Select a mode with `--sandbox MODE`, `MINT_SHELL_SANDBOX`, or [user configuration](cli.md#user-configuration). The [runner](../src/adapters/workspace/process/shell_process.cpp) uses `sandbox-exec` on macOS and prefers `bwrap` on Linux, falling back to [Linux Landlock + seccomp](../src/adapters/workspace/process/sandbox_linux.cpp) (blocking out-of-workspace writes and `AF_INET`/`AF_INET6` sockets) when `bwrap` is unavailable, and failing closed if no backend works. Caveat: because Landlock rules are additive, `workspace-write` under Landlock cannot carve read-only `.git`/`.mint`/instruction paths out of a writable workspace root the way `bwrap --ro-bind` does. Sandboxes restrict writes and network access, though read access can still reach outside the workspace; check the policy line in each approval prompt.

The [command handler](../src/adapters/workspace/process/command.cpp) accepts UTF-8 scripts up to 16,384 bytes (multi-line `\n` and `\t` allowed; `\r`, `\0`, and unsafe controls rejected) with a timeout of 1 to 600 seconds (default 30), optional validated workspace-relative `cwd`, and live streaming output callback. `--verify` remains single-line. It pins the working directory before prompting and rechecks its identity before launch. Foreground commands receive EOF on stdin. The POSIX runner starts `/bin/sh -c` in a separate session. On metadata-less WSL2 DrvFS 9p mounts, `run_git()` injects `-c core.fileMode=false` automatically (though CRLF working-tree endings vs LF index can still show `M` in Git status). Both platforms pass an allowlist of runtime, build and proxy variables to children. Review your tools and proxy settings before enabling execution.

### Windows execution

The [Windows runner](../src/adapters/workspace/process/shell_process_windows.cpp) probes explicit absolute `PATH` directories once for PowerShell 7 (`pwsh.exe`, setting `$PSNativeCommandUseErrorActionPreference = $false`) and falls back to Windows PowerShell 5.1 from the system directory with `-NoProfile -NonInteractive`, UTF-8 input and output, and a `2>&1` guard so `NativeCommandError`/`NativeCommandErrorMessage` with `$LASTEXITCODE == 0` stays exit 0. The native runner supports only `--sandbox off` and rejects requests for filesystem or network restrictions before launching a shell or hook.

The [process adapter](../src/infra/platform/process/windows_process.cpp) uses overlapped named pipes (avoiding polling sleeps) and starts children in a [Windows job object](https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects) with a [handle allowlist](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute). For stdio MCP and LSP, `.cmd`/`.bat` shims unwrap direct npm `node.exe` targets or fall back to safe `cmd.exe /d /s /c` invocation rejecting shell metacharacters. Cancellation, timeouts and session cleanup stop the managed process tree. Job objects manage process lifetime. Commands still run with the user's filesystem and network permissions.

Git, stdio MCP and LSP launch executables directly. Put `git.exe` on `PATH` for review and worktrees. Use an explicit executable path or a name in an absolute `PATH` directory. Quote paths containing spaces. For scripts, specify an interpreter such as `python.exe "C:\Tools\My Server\server.py"`. Mint does not implicitly search the workspace for executables.

### Discovering project checks

`mint --checks` and `/checks` list local check IDs and commands without calling a provider or running commands. With `--shell --verify auto`, Mint picks a single candidate or opens a selector when several match. In interactive line mode enter a number or ID. When stdin is piped, multiple matches require a configured ID or an explicit command. Mint leaves the piped question intact and prints the choices. Cancel the selection to exit before sending your question. All checks follow the same shell approval policy.

To remember a preferred candidate, set `{"verification":"build/vcpkg-osx-release"}` in `settings.json`, using an ID from `mint --checks`. A trusted project preference overrides the user preference. The ID must match a discovered candidate, and no command is imported from the setting. If the configured ID disappears or discovery returns no candidates, Mint stops before sending the question. Use `--verify COMMAND` to override discovery.

| Project marker | Candidate |
| --- | --- |
| Root `CMakeLists.txt` and a CTest build in `build` or an immediate child | Build that directory, then run CTest with `--no-tests=error --output-on-failure` (cached source dir must match workspace). |
| Root `pytest.ini`, `.pytest.ini`, or pytest section in `pyproject.toml`, `tox.ini` or `setup.cfg` | `python3 -m pytest -q` on POSIX, `python -m pytest -q` on Windows |
| Root `Cargo.toml`, `go.mod` or `Package.swift` | `cargo test`, `go test ./...` or `swift test` |
| Root `package.json` and a recognized lock file | `npm test`, `pnpm test`, `yarn test` or `bun run test` |

[Discovery](../src/adapters/workspace/context/verification.cpp) skips symlink markers and unsafe build directory names and uses fixed command templates. For Windows multi-configuration builds, Mint selects the first available configuration from `Release`, `Debug`, `RelWithDebInfo` and `MinSizeRel` and uses it for both build and test. A failed build stops verification before CTest runs. Because running tests executes project code, inspect the preview and pick an appropriate sandbox.

### Checking a task before completion

Pass `--shell --verify CMD` with a question or chat using a command that validates current sources and fails if no tests run (for CMake projects, include the build step so you do not test stale binaries):

```sh
mint --edit --shell --session fix \
  --verify "cmake --build build && ctest --test-dir build --no-tests=error --output-on-failure" \
  "Fix the failing tests."
```

Mint holds each draft answer until the command exits 0. The command runs through `run_command` with your hooks, sandbox, 120-second timeout and approval policy. A check needs no extra model call. Shell side effects remain outside checkpoints. If the captured output includes a CTest summary, Mint displays the reported test total and failure count alongside the local exit status.

| Outcome | Behavior |
| --- | --- |
| Exit zero | Accept the answer (covers only what the command actually tested). |
| First nonzero exit | If tools are allowed and at least two requests and two tool slots remain, feed the draft and bounded diagnostic back to the parent for one repair pass within the original [budget](context.md#limits-per-question). |
| Repair | Allow a recheck only after a successful write or command during the repair (reads, plan updates, or claims of success do not qualify). |
| Rejected check, timeout, signal, cancel, exhausted budget, or failed recheck | Stop without accepting the answer (one-shot exits nonzero). Check any [file checkpoints](sessions.md#file-checkpoints) before continuing. |

In chat the check applies to every submitted question until exit, and resuming in a new process requires passing `--verify` again. The model cannot replace the command string, though command output can still contain sensitive data sent to the provider.

### Output and background jobs

- The [launcher](../src/infra/platform/process/child_process_posix.cpp) and [pipes](../src/infra/platform/process/pipe_posix.cpp) handle spawning, cancellation, and draining (nonblocking on the parent end only). Combined stdout and stderr keep the first and last 4 KiB on overflow after [text filtering](../src/engine/core/text.cpp) strips invalid bytes and control characters.
- Truncated runs return a `spill_id`. [In-memory spill storage](../src/adapters/workspace/process/spill_store.cpp) holds up to 2 MiB per entry, 16 entries, and 8 MiB total for 30 minutes so the parent can page `read_spill` instead of rerunning the command.
- `/jobs run CMD` (and model-exposed `start_job`, `list_jobs`, `read_job`, and `stop_job` when shell is enabled) requires `--shell` and follows the job approval policy. `/jobs`, `/jobs output ID`, and `/jobs stop ID` stay local. The [job store](../src/adapters/workspace/process/job_store.cpp) rechecks capacity after approval, caps concurrent jobs at 4, and keeps the newest 256 KiB of output per job.
- Nonzero exits, signals, and timeouts return tool errors with captured output. `Ctrl+C` stops the process group and reaps the shell (detached descendants may survive), and failed commands can still leave workspace changes.

## External tools and hooks

Only enable trusted executables and scripts: configured servers and hooks can run without per-call shell prompts, and marking a tool read-only only controls what Mint exposes to the model (not the process's OS privileges).

```sh
mint --skills
mint --skill review-style --hook pre_tool="./scripts/check_tool.sh" "Review the changes"
mint --mcp-server "python3 server.py" --mcp-tool lookup_item "Look up alpha"
mint --lsp-server "clangd --background-index" "Find Widget and its references"
```

| Extension | Behavior |
| --- | --- |
| [Skills](../src/adapters/workspace/context/skills.cpp) | Scans project skill directories before user skills. Toggle with `/skills`, `/skill use NAME`, `/skill drop NAME`, or `/skill clear`. Unactivated skills are advertised in a compact catalog (up to 4 KiB) with an on-demand `load_skill` tool (up to 4 per turn). Max 4 active files, 16 KiB each, 32 KiB combined; skills only add instructions and grant no permissions. |
| [Custom agents](../src/adapters/workspace/context/agents.cpp) | Discovers non-symlink Markdown profiles (up to 16 KiB) in `.mint/agents`, `.agents/agents`, `.claude/agents`, and `$MINT_HOME/agents`. Supports YAML frontmatter (`description`, `tools`, `max_steps` up to 32). Inspect with `mint agents`, `mint --agents`, `/agents`, or `/agent`; activate with `mint --agent NAME` or `/agent use NAME`. Listed `tools` strictly intersect the launch permissions at both schema and execution time. In `delegate_task`, selecting a named profile requires native delegation. |
| [Custom commands](../src/adapters/workspace/context/custom_commands.cpp) | Discovers non-symlink Markdown slash-command templates (up to 32 files, 16 KiB each) in `.mint/commands`, `.agents/commands`, `.claude/commands`, and `$MINT_HOME/commands` (project overrides user; built-in commands always take precedence). Supports optional `description` and `argument_hint` frontmatter, `$ARGUMENTS` substitution (or automatic `Arguments:` suffix), and inspection via `/commands`. |
| [Hooks](../src/app/workspace_host.cpp) | One `--hook EVENT=CMD` per event, overriding the corresponding settings hook. Metadata arrives as JSON on stdin. Events are `pre_turn`, `pre_tool`, `post_tool`, `post_turn`, and `stop` (allows a bounded repair pass when blocking a draft answer). Hooks may return structured JSON (`{"decision":"block"|"allow","reason":"...","system_message":"..."}`) or fall back to plain-text stderr/stdout with exit code semantics; explicit `"block"` blocks even on exit 0, and explicit `"allow"` overrides nonzero exit. `system_message` from `pre_turn` is forwarded to the parent turn. Plan bookkeeping and child-internal reads are outside these hooks. `MINT_HOOK_TIMEOUT_SECONDS` defaults to 5 (range 1 to 30). |
| [Editor and clipboard](../src/infra/platform/include/platform/desktop.h) | `Ctrl+G` and `/edit [TEXT]` open a temp draft (`0600` on POSIX) in `MINT_EDITOR`, `VISUAL`, or `EDITOR` (`notepad.exe` fallback on Windows). `/paste` and `/attach clipboard` queue clipboard images (PNG or 24/32-bit DIB encoded to PNG on Windows; `wl-paste`, `xclip`, or `pngpaste` on POSIX). |
| [MCP](../src/adapters/mcp/mcp_client.cpp) | Pass a server command or `--mcp-url URL` and `--mcp-tool NAME` (or `"allowed_tools": ["*"]`, capped at 64 tools). Multiple configured MCP/LSP servers initialize concurrently at startup while preserving deterministic registration order. Translates local `$ref` (`#/$defs`, `#/definitions` with cycle guard), `anyOf`/`oneOf`, and `additionalProperties`. Wildcard tools require `annotations.readOnlyHint: true` to stay read-only (otherwise write-gated via approval); explicitly allowlisted tools stay read-only unless `readOnlyHint: false` or `destructiveHint: true`. Wildcard servers advertising `capabilities.resources` also register read-only `mcp_[<server>_]list_resources` and `mcp_[<server>_]read_resource` tools. Tools stay unavailable to worker agents. |
| [LSP](../src/adapters/lsp/lsp_client.cpp) | Exposes symbols, definitions, implementations (`lsp_implementation`), call hierarchy (`lsp_incoming_calls`, `lsp_outgoing_calls`), references, hover and diagnostics. Use `lsp_servers` in settings to route by extension. Local file URIs must resolve inside the workspace. |

MCP and LSP share [command parsing](../src/infra/stdio/command.cpp) and a stdio transport for [POSIX](../src/infra/stdio/process_posix.cpp) and [Windows](../src/infra/stdio/process_windows.cpp). Each adapter sets its own size caps and environment allowlist. `MINT_MCP_TIMEOUT_SECONDS` and `MINT_LSP_TIMEOUT_SECONDS` default to 15 (range 1 to 60). Builds without process support link a [stub](../src/infra/stdio/process_stub.cpp). See [server integration tests](../tests/integration/servers).

### LSP diagnostic freshness

The [LSP channel](../src/adapters/lsp/channel.cpp) processes server requests and notifications while waiting for a response. [Open documents](../src/adapters/lsp/document.cpp) keep diagnostics with the current text revision. Changing or closing the document clears the report. Notifications with mismatched versions are ignored. For older servers that omit version information, Mint can only use arrival order.

When the server supports pull diagnostics, Mint requests a report. With push-only servers, it briefly waits for incoming messages, including on the first diagnostics query. A pending report means the server has not confirmed a result. A confirmed empty report returns `No diagnostics reported.`. Workspace symbol queries retain successful responses and identify partial results if another server fails.

## C++ integration changes

Hosts loading `settings.json` now link `mint_settings` and include [`settings/settings.h`](../src/adapters/settings/include/settings/settings.h) in place of `providers/settings.h`. The application assembles the settings adapter alongside `mint_providers`. Clients that only use models still link `mint_providers`.

Rebuild hosts against the new `EditApproval` and `CommandApproval` types. They carry the workspace-relative path or unformatted command alongside the preview. Existing callbacks taking `std::string_view` still receive the preview through a conversion. Structured approval data is valid only for the callback duration.

## Adding a tool

Register a declaration and handler in [workspace_tools.cpp](../src/adapters/workspace_tools/workspace_tools.cpp). This snippet adds a UTF-8 byte counter (not registered by default):

```cpp
tools.add({"byte_count", "Count UTF-8 bytes.",
           {{"text", ParameterType::String, "Text to measure"}}},
          [](const ToolArguments& args) {
              return std::to_string(std::get<std::string>(args.at("text")).size());
          });
```

One `ToolSpec` drives both protocol schemas and local defaults. The [registry](../src/engine/tools/tool_registry.cpp) rejects unknown fields, checks types and ranges, and validates arguments before calling the handler. Register writes with `add_write` and commands with `add_command`, checking permissions and cancellation before running. See [tool registration tests](../tests/unit/adapters/workspace_tools) and [workspace integration tests](../tests/integration/workspace).
