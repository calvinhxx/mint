# Sessions, checkpoints and recovery

[Architecture](architecture.md) · [Edit approvals](workspace.md#file-permissions-and-review) · [History and summaries](context.md)

To inspect past edits safely, run `mint --resume work` in the same project and use `/checkpoints` and `/diff`. To undo changes, restart with `mint --edit --resume work` and review the preview. Resuming never writes files, reruns tools, or resends unfinished prompts on its own.

## Saving and resuming conversations

```sh
mint --edit --session work
mint --sessions
mint --resume work
```

| In chat | Behavior |
| --- | --- |
| `/save work` | Saves chat history and checkpoints and turns on autosave (a new name creates a copy). |
| `/sessions`, `/resume`, `/resume work` | List local sessions, choose a compatible recent session or open one by name. Save or clear unsaved turns first. |
| `/rewind [N]`, `/rewind pick` | Remove the last N exchanges (default one) or pick the question to rewind to. The selected question and later turns are removed. |
| `/fork experiment` | Branches history and checkpoints; `forked_from` records source name and revision (or `anonymous`). Process budget stays shared. |
| `/history`, `/export notes.md` | Shows full retained exchanges, or writes a new Markdown file (refuses to overwrite existing files). |
| `/new`, `/clear` | Detaches from disk and starts a fresh anonymous chat; saved sessions stay intact. |
| `/sessions rename TITLE` | Set the active saved chat's display title (up to 160 UTF-8 bytes). Its ID and file paths stay stable. |
| `/sessions search TEXT` | Match names or display titles in up to 100 recent compatible sessions. |
| `/sessions delete NAME` | Deletes an inactive saved session (switch away first if active). |

By default, a chat starts anonymously. `mint --auto-session` assigns a fresh name and saves completed turns and any file checkpoints in plain text. `mint --resume-last` opens the most recently modified compatible snapshot. The interactive `/resume` picker uses the same workspace and endpoint filter. Inspect the selected conversation before submitting a follow-up.

Rewind leaves workspace files, file checkpoints, input history, older summaries and run spending intact. It clears pending approval and interrupted task state. Mint restores the most recent surviving plan when available. It retains up to 32 plan revisions and may drop older revisions to fit the 4 MiB snapshot limit. A legacy snapshot binds its only plan to the last exchange.

The [session store](../src/adapters/session/session_store.cpp) matches the canonical workspace root, session name, and main provider's protocol and endpoint. You can swap models on the same route, though edit, shell, and delegation flags must be passed again on restart. Neither a saved session nor a [restored plan](runtime.md#planning-and-execution-tracking) grants permissions.

Sessions are saved in plaintext. Anonymous chats live in memory until saved or forked; named sessions go under `$MINT_HOME/sessions` (default `~/.mint/sessions`). On POSIX, [session_file.cpp](../src/adapters/session/session_file.cpp) creates directories with mode `0700` and files with mode `0600` (appending a WSL2 DrvFS hint when a 9p mount lacks `metadata`; Windows inherits directory permissions and enforces `FILE_ID_INFO` read receipts for `turn_journal`, `undo_journal`, and `session_sync`). Keep that directory private, since saved answers and summaries may quote code, secrets, or tool output.

| Stored data | Contents |
| --- | --- |
| Chat JSON | Workspace path, endpoint tag, name, revision, completed pairs (`exchanges` stays strictly `{question, answer}`), optional top-level `tool_traces` metadata (`name`, `target`, `failed`, `summary`). Targets omit command arguments, URLs and search queries. Successful built-in edits and commands can include a bounded first-line status. Traces omit delegation and clarification replies. Other fields include an optional plan, summaries, provenance, and recovery pointers (no credentials, raw streams, or provider replay fields). |
| `.checkpoints` | Full before/after file bytes, file versions, and retired hunk IDs (never placed in chat JSON or model requests). |
| `.edit` | Approved write intents, staged identities, and receipts for an interrupted turn. |

The [storage guard](../src/engine/core/session.cpp) halves retained pairs once history passes 4,096 exchanges, and trims toward 2 MiB if estimated escaped history passes 3 MiB (always keeping the newest exchange). Huge snapshots can still hit the 4 MiB JSON limit. Storage trimming never starts a paid summary; [model-window compaction](context.md#model-window-and-occupancy) runs independently.

## Timeline

Open `/timeline` to browse the retained question and answer pairs, newest first. `/timeline N` goes directly to a retained exchange, counted from one in chronological order. A file edit label appears only when a saved link still points to an available checkpoint. Older snapshots without a link, failed turns with file edits and expired snapshots cannot be paired by position. Use `/checkpoints` to inspect the remaining file history independently.

- Inspect the answer or the linked diff without a model request.
- Rewind the conversation to before that question, leaving files alone. Summarizing through a question keeps later exchanges and uses local excerpts.
- Run `/timeline fork N NAME` to copy the chat through question N into a new local session. The current file state and checkpoint stack stay intact. The parent session is untouched.
- In edit mode, preview file undo for the linked checkpoint. Combined undo and chat rewind are available only for the latest exchange paired with the latest checkpoint. Confirm the full file preview with `undo`. A decline, incomplete undo or uncertain checkpoint write keeps the conversation. File undo and chat rewind are separate writes. If the second write fails, inspect the files and reload the session before continuing.

`/changes all` shows the retained diffs by checkpoint, newest first. `/changes all ID` narrows the view. Use `/changes comment` to select a file or remaining hunk and write feedback. Review accumulated feedback with `/changes notes` or remove it with `/changes clear`. The next ordinary question carries the notes as literal text without expanding mentions or links inside them. Notes live in memory until submission and become part of the submitted prompt. For safety a submission containing notes does not create an automatic continuation prompt.

## Continuing an interrupted task

`/resume NAME` opens a session offline. Run `/continue show` to check a paused question and plan, `/continue` to start a fresh turn, or `/continue clear` to drop the pause record without touching files, history, or checkpoints. From a new process, run `mint --resume NAME --continue` with any needed launch flags.

Once tool work has started, the [runtime](../src/engine/runtime/agent_runtime.cpp) can pause on cancellation, connection failure, HTTP 408/429/5xx, exhausted inference budget, or a [stalled loop](runtime.md#detecting-stalled-work). Each session keeps one pause slot; a newer interruption can replace it, and a successful continuation clears it. Anonymous chats need `/save NAME` to survive exit.

- The record stores the original question (up to 8 KiB), working plan, tool counts, and up to 256 action fingerprints, leaving out provider replay, raw tool output, and expanded file mentions. Schema-validated prompts and Git reviews do not create pause records.
- Continuing checks the live workspace, project rules, and fresh file references, asking the model to inspect current state first. The [tool registry](../src/engine/tools/tool_registry.cpp) blocks exact repeats of prior edit or command attempts (after applying defaults), even under a new call ID. A different command can still have the same effect, so review every approval.
- Pass the same `--verify` command when resuming a checked task (it asks for fresh approval); a [planning task](runtime.md#plan-mode) resumes read-only.
- If approved execution pauses, the record pins the reviewed request and proposal so later turns cannot overwrite the goal; if compaction dropped that pair, Mint asks for a new plan before sending anything.
- Each continuation gets a new per-question budget while the process keeps cumulative spend and active holds (a restart starts a new run ledger).

Ordinary sessions write pause records during normal unwind after an interruption. A hard kill can leave only the [edit journal](#recovering-a-named-session), which handles file recovery separately from the agent loop.

## Durable tasks

Use `--durable` to save recovery points while a text task runs. Supply `--session NAME`, resume a named chat, or let Mint generate a name. Use `mint --sessions` to find an automatically named task. Durable mode is available for questions, interactive chat, planning and continuation. It excludes attachments, JSON Schema output, Git review requests and server mode. Regular `--json` output works.

```sh
mint --durable --session audit --delegate --parallel-subagents "Review parsing and tests independently."
mint --resume audit --task-status
mint --resume audit --continue --delegate --parallel-subagents
```

1. The [runtime](../src/engine/runtime/task_recovery.cpp) saves the original prompt before the first inference, then records guidance, plans, completed batches, worker transitions and action fingerprints. A worker can finish and publish its report while a sibling is still running. The parent writes all recovery points.
2. A per-session OS lock prevents another durable turn from taking over a live task. Process exit releases the lock. A leftover `.task-lock` path does not indicate a live owner. Revision checks still reject stale publications. The pause record and edit journal use the same atomic session index.
3. Inspect the last committed state with `--resume NAME --task-status` or add `--json`. This offline read requires no credentials, sends no request and leaves the edit journal intact. The saved state can show `running` after a crash. It is a snapshot, not a liveness probe.
4. Run `--resume NAME --continue` in the same workspace and endpoint with any required launch flags and the original verification command. Continuation inherits durability. It starts a new parent inference, refreshes file mentions and clears temporary grants. Without `--delegate`, the parent receives worker IDs, dependencies and states only. With delegation, it can reuse historical reports and request unfinished work. Pending calls never execute merely because they were present on disk.
5. A successful answer removes the recovery record. In chat, use `/continue show` to inspect the question and plan, or `/continue clear` to discard a pause. File checkpoints remain independent.

**Storage and limits.** The local session is plaintext. Alongside the existing pause fields, durable mode stores up to eight [worker records](runtime.md#durable-investigations) with task text and bounded reports. Reports may quote source files. No provider replay, permission grants or executable command arguments are needed for recovery. An attempted action is recorded before approval and execution, so even a declined or interrupted attempt can block an identical retry. Check the live workspace before proceeding. A crash can interrupt in-flight work before its result is recorded. External effects, paraphrased commands and billing cannot be rolled back.

### Interrupted worker merges

With [parallel edits](runtime.md#parallel-worker-edits), `staged` means the worker returned a private draft or report awaiting acceptance. Mint saves its assignment and counters. Draft bytes and provisional reports stay in memory. After a process exit, inspect `--resume NAME --task-status` and the working files. Resume with `--resume NAME --continue --edit --delegate-edit` and the original verification flags. The parent must request fresh work if needed. Previously attempted actions are still protected against replay, including attempts later rolled back.

Before publication, terminating the CLI discards all drafts. During publication and verification, the ordinary file journal can already contain receipts for some or all files. Reopening the named session reconciles them into an undo checkpoint. Inspect `/diff` before continuing. A process kill cannot execute the in-process rollback handler. External effects of a verification command remain outside file checkpoints.

## File checkpoints

Interactive chats and named one-shot edits record [checkpoints](../src/engine/checkpoints/include/checkpoints/checkpoints.h): each modified turn stores the exact bytes on disk before Mint's first approved write and the final version published. Existing staged, unstaged, and untracked changes form the baseline, and undo never runs Git or touches the index, chat, or usage.

Mint tracks `edit_file`, `apply_edits` and `create_file`. Approved edits can remain on disk after a later model error, cancellation or save failure. `delete_file`, `move_file`, shell commands, background jobs and external tools stay outside file undo checkpoints.

On native Windows, start with `mint --edit --session work` and reopen with `mint --edit --resume work`. Checkpoints record Windows file IDs, parent identity, timestamps and file attributes. A different file with the same contents cannot inherit permission to undo. Use the same operating system and workspace to resume. WSL2 and native Windows use different file identities and session locations.

The stack keeps up to 12 changed turns, 32 file records, and 32 MiB of combined before/after bytes. When a turn ends, Mint drops files reverted to their starting bytes before evicting the oldest full turns (empty newly created files still count, and reverting within one turn can refresh a linked identity without evicting history). An edit that would exceed limits on its own is rejected before prompting. Checkpoints also count up to 256 shell approvals (including failed commands) and block the next approval before prompting.

## Selective undo

Use `/changes` for an overview and `/changes pick` to select a file by checkpoint. In edit mode you can keep the change or preview undo for the whole file or a remaining hunk. Only an explicit `undo` confirmation applies the preview. Changes blocked by a later checkpoint are viewable. `/changes git [BASE]` shows an offline Git preview, including changes outside Mint's file tools.

| Command | Selection |
| --- | --- |
| `/checkpoints` | Lists groups and marks changed paths or newer edits blocking undo. |
| `/diff`, `/diff 2` | Shows saved before/after diffs for the latest or chosen group (later user edits are excluded). |
| `/diff 2 src/a.cpp "docs/my notes.md"` | Shows only those paths and their hunk IDs. |
| `/undo`, `/undo 2` | Previews all remaining files in one checkpoint. |
| `/undo 2 src/a.cpp src/b.cpp` | Previews exact paths in checkpoint 2. |
| `/undo 2 --skip-conflicts` | Proposes only verifiable files and skips conflicts discovered during approval (paths may follow the flag). |
| `/undo 2 --hunk 1,3 src/a.cpp` | Selects individual blocks in an existing file. |
| `/undo --hunks src/a.cpp` | Tries every remaining block for that file in the latest checkpoint. |

[Argument parsing](../src/cli/commands/checkpoint_args.cpp) takes exact workspace-relative paths (quote spaces and double embedded quotes; use `/diff -- 7 -draft` for numeric or dash-leading names). Unknown, duplicate, or invalid paths reject the whole command, and directories or globs are not expanded.

Type `undo` to confirm, or press Enter to cancel. By default any unverifiable selected path stops the operation; `--skip-conflicts` skips conflicting paths without adding anything excluded from the preview. If nothing can be undone, Mint skips the prompt.

### Working across checkpoints

Suppose Mint edited `a.cpp` and `b.cpp` in checkpoint 2, then `b.cpp` and `c.cpp` in checkpoint 3, and you later edited `c.cpp`:

```text
Checkpoint #3  2 files
  M  b.cpp
  M  c.cpp  [changed or unavailable]
Checkpoint #2  2 files
  M  a.cpp
  M  b.cpp  [newer checkpoint #3]
```

Run `/diff 2 a.cpp`, then `/undo 2 a.cpp` or `/undo 2 --skip-conflicts` to restore just `a.cpp`. To roll `b.cpp` back further, undo it in checkpoint 3 first. Omitting the ID always targets the latest group, even if every file conflicts.

[Edit history](../src/adapters/workspace/editing/edit_history.cpp) checks later groups for the same path or any ancestor/descendant overlap (a skipped file still blocks older edits on that path). [Undo execution](../src/adapters/workspace/editing/checkpoint_undo.cpp) restores files in reverse order, rechecking each under the directory lock and deleting created files only when identity and bytes match.

Replacing a file changes its inode; an earlier checkpoint adopts the new identity only along an uninterrupted version chain. Cancellations, I/O errors, and journal errors halt further writes. Completed paths leave the group while skipped and unselected ones keep their IDs. Multi-file undo runs step by step, so an independent writer can still race the final rename or unlink. Recovery preserves bytes and ordinary permissions (not ownership, timestamps, ACLs, or extended attributes).

## Hunk undo

Say you added lines above Mint's change and rewrote its second block. Run `/diff 2 src/a.cpp`, then `/undo 2 --hunks src/a.cpp`: Mint previews safe blocks, skips overlaps, and keeps your new lines. After approval, a skipped `Hunk #2` keeps its ID across restarts.

- [Diff generation](../src/adapters/workspace/editing/checkpoint_diff.cpp) and the [hunk splitter](../src/engine/checkpoints/checkpoint_hunks.cpp) share 1-based IDs for one existing file (up to 256 blocks). New files need whole-file undo, and unknown or retired IDs fail before prompting.
- Both hunk modes skip overlapping or ambiguous ranges. Timestamp-only changes before preview still pass when identity checks out, while whole-file undo demands the exact recorded version. Replaced files, changed permissions, or newer overlapping checkpoints can block both modes.
- The [merge planner](../src/adapters/workspace/editing/hunk_merge.cpp) reverses retired blocks and maps selected ranges across unrelated edits using unique matches with neighbor or boundary anchors (deleted lines need adjacent anchors; exact candidate comparisons cap at 128 MiB). Ambiguous joins and overlapping same-line edits are skipped.
- Mint builds one replacement from the live snapshot and cancels if anything changes during preview, even outside selected blocks. Hunk undo never falls back to whole-file undo, and retired IDs are recorded without treating your later edits as Mint changes.

## Recovering a named session

[Session operations](../src/engine/runtime/session_lifecycle.cpp) verify the revision before inference and again under a directory lock when publishing. Failed or cancelled turns add no exchange, though a published edit can still leave a checkpoint (including on turn 1).

| Observation | Next step |
| --- | --- |
| Another process updated the session | Reload with `/resume NAME` or save a copy before continuing. |
| Save failed before index publication | The answer stays in memory with autosave off; run `/save NEW_NAME`. |
| Index published but directory sync failed | Writes and inference pause; run `/resume NAME` and check `/checkpoints` (the revision may already include the answer). |
| `unfinished edits` or `unfinished undo` | Confirm the earlier writer exited, resume, then review remaining paths. |

Saves write a new private archive and atomically replace the JSON index with its generation ID (answers without edits reuse the existing archive). Failures before publication keep the old generation; directory sync errors can leave both until verified. File writes and session publication happen separately.

The [codec](../src/adapters/session/checkpoint_codec.cpp) reads v1 and v2 archives with their original splitters and writes v3 with a per-file splitter (older binaries cannot read v3). Checksums catch accidental corruption; missing, bad, or mismatched archives stop resume without replacing the active chat. Changed workspace files keep their saved diff viewable and block unsafe undo.

### Recovery after process termination

The [turn journal](../src/adapters/session/turn_journal.cpp) holds a per-session writer lock from preparation through turn completion. Preparation failures stop the write; after a visible write, failing to publish its receipt pauses further edits.

| Interruption point | Durable evidence | Action on resume |
| --- | --- | --- |
| Before approval or intent publication | Previous session revision | Keep the prior checkpoint stack; this operation did not modify the path. |
| After intent publication | First preimage, intended bytes, staged identity, and earlier receipts | Compare against the live file, skipping unpublished creates or unchanged baselines; only the exact staged file and bytes prove a completed write. |
| After recording the receipt | Full post-publication version and bytes | Fold the write into the interrupted group; block undo on that path if the live file changed. |
| After publishing the completed stack | New checkpoint generation with no journal pointer | Load the saved group once; unreferenced records do not trigger recovery. |

[Reconciliation](../src/adapters/workspace/editing/checkpoint_recovery.cpp) refuses live writers and damaged journals, verifying the parent directory, staged identity, metadata, and exact bytes before accepting a pending write. Unverified items fall back to the last confirmed edit or a read-only conflict, and crashes can leave stray staging files. Recovery handles process termination, not sudden power loss.

### Resuming an interrupted undo

Run `mint --edit --resume work`. If two of five files in checkpoint 3 finished restoring, `/diff 3` lists the remaining three so you can pick paths or hunk IDs and approve again (the remaining set may include paths you had not selected earlier).

[Undo progress](../src/engine/checkpoints/undo_progress.cpp) points to the immutable generation, group ID, and original file count. The [journal index](../src/adapters/session/journal_index.cpp) tracks `newer` groups and descending `slots` for selective runs, keeping one pending entry and the existing receipt prefix. Hunk intents also store selected IDs and a result checksum checked against the staged file before retiring those IDs.

| Evidence | Recovery behavior |
| --- | --- |
| Recorded completion | Drops the path from the remaining group even if later edited or recreated; older linked checkpoints receive only the version recorded at restore. |
| Pending replacement matching staged identity and original bytes | Marks complete and keeps the full restored identity for earlier linked checkpoints. |
| Pending deletion with verified absent target | Marks complete. |
| Pending entry without proof of completion | Keeps the original expected version; changed or unreadable targets stay conflicted. |
| `skipped` receipt after a late conflict | Keeps the original entry without retrying. |
| All selected operations finished before final archive publication | Removes completed paths only and retires the checkpoint once empty. |

See [session tests](../tests/integration/session) for lifecycle and disk storage, [checkpoint tests](../tests/integration/checkpoints) for late conflicts, crashes, partial undo, and hunk IDs, and [journal tests](../tests/unit/adapters/session) for publication failures.
