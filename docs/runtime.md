# Agent runtime

[Architecture](architecture.md) · [Embed Mint](development.md#embedding-and-optional-adapters) · [Budgets and context](context.md)

The [runtime](../src/engine/runtime/agent_runtime.cpp) manages one active conversation: it checks session revisions, runs the [agent loop](../src/engine/agent/agent.cpp), settles usage, finalizes file checkpoints, and saves named sessions. See the [runtime host example](../tests/embedding/runtime.cpp) for a runnable setup with a fake provider.

## Running a turn

```cpp
mint::AgentRuntime runtime(std::move(tools), std::move(models), std::move(config));
const auto result = runtime.ask(question, options, events);
if (result.answered()) show_answer(result.answer);
if (result.status != mint::TurnStatus::Completed) show_error(result.error);
if (const auto& usage = runtime.last_usage()) show_usage(usage->budget.snapshot());
```

`TurnOptions` sets project guidance, history limits, streaming, and cancellation; optional `AgentEvents` callbacks receive progress and tool details during that single call. Callbacks may inspect runtime state, while reentrant mutations throw `std::logic_error` before modifying history or budgets.

| Turn status | Answer and session | Next action |
| --- | --- | --- |
| `Completed` | Final exchange is in memory and any autosave succeeded. | Continue the conversation. |
| `Cancelled` | No exchange or plan update was committed. | Check usage and any workspace changes. |
| `Failed` | Turn stopped before completion; history keeps the last successful exchange. | Inspect `error` and usage before retrying. |
| `SaveFailed` | Answer and plan are in memory. | If `requires_resume` is set, reopen the named session; otherwise save under a new name. |

`last_usage()` covers failed calls and active reservations. If optional context reporting fails, Mint marks `context.unavailable` while keeping the answer and usage. Successful `open()` and `clear()` reset `last_usage()`; [process totals](context.md#cumulative-cost-across-turns) carry across conversations.

## Engine dependencies

Arrows show direct CMake links under [`src/engine`](../src/engine). The dashed arrow is private, and `session_api` is an interface target.

```mermaid
flowchart TD
    runtime[mint_runtime] --> agent[mint_agent]
    runtime --> inference[mint_inference]
    runtime --> repository[mint_session_api]
    agent --> tools[mint_tools]
    tools --> core[mint_core]
    inference --> core
    repository --> core
    repository --> checkpoints[mint_checkpoints]
    checkpoints -.-> core
```

- Lower-level `Agent::ask` takes a caller-owned session and a [model callback](../src/engine/core/include/core/model.h). `ModelRouter` selects the provider and rate per role, and each tool declaration drives schema generation, validation, and defaults.
- A `Turn` holds the question, selected history, instructions, and finished steps; each `Step` pairs one model reply with results in call order. Only a successful answer commits the exchange and working plan, though approved edits can survive a failed turn.
- Pass a [SessionRepository](../src/engine/session_api/include/session_api/session_repository.h) as the fourth constructor argument for named sessions. [Session operations](../src/engine/runtime/session_lifecycle.cpp) verify revisions before changing state, so a failed open keeps the current chat and task board.
- Display code can include [result.h](../src/engine/runtime/include/runtime/result.h) and [usage.h](../src/engine/inference/include/inference/usage.h) without pulling in providers or storage.

## Steering an active turn

The terminal's `/steer TEXT` supplies an update to the current question. An embedded host can supply `TurnOptions::take_guidance`, a nonblocking callback returning the next UTF-8 update or an empty string. Only the owner thread polls this callback, before a parent model request, at a tool batch boundary or before accepting a draft. A running tool or parallel group completes before the next boundary. Use cancellation to interrupt active work.

Mint sends guidance as user text. It keeps completed results, marks unstarted calls as skipped in provider replay and requests a fresh decision. Skipped calls have no permission prompt or tool handler. The original batch still counts toward the tool limit. The model's next request uses the existing budget and permissions. Guidance does not start a separate turn or run a slash command.

`AgentEvents::guidance_received` receives each labeled update. Completed questions include these updates in their user message. Recovery keeps the original prompt and updates together when the task supports recovery and the combined text fits 8 KiB. If the last request has already been used, the outdated draft is rejected and a recoverable task can be resumed with `/continue`.

## Runtime events

Keep the move-only subscription returned by [`subscribe`](../src/engine/runtime/include/runtime/agent_runtime.h) alive as long as you want events.

```cpp
auto subscription = runtime.subscribe([](const mint::RuntimeEvent& event) {
    if (const auto* update = std::get_if<mint::BudgetUpdated>(&event.data)) {
        std::cout << event.turn_id << "  " << update->budget.requests << " requests\n";
    }
});
const auto result = runtime.ask("Which project is this?");
```

Each [event](../src/engine/runtime/include/runtime/event.h) owns its payload, so copy it if you need it after the callback returns. Turn IDs start at 1 and run across session switches; sequences start at 1 per turn. Agent `0` is the parent, and positive IDs follow child launch order within the turn.

| Event | Meaning |
| --- | --- |
| `TurnStarted` | Runtime accepted a question for validation (a stale session or early cancel can stop it before inference). |
| `InferenceRetry` | Next HTTP attempt, delay in milliseconds and status code. Zero indicates a connection failure. The logical request count stays unchanged. |
| `InferenceStarted`, `InferenceFinished` | One router call for the given agent and step (local preflight errors still emit these with no billable request). |
| `ToolStarted`, `ToolFinished` | Each parent call has a 1-based index within the turn. Step zero covers approved [link reads](cli.md#reading-links) before the first inference. Each read consumes a tool slot and runs through applicable tool hooks. `reused` marks cache hits and undeclared model tool names appear as `unknown`. |
| `PlanUpdated` | Provisional plan update with total, completed, and blocked counts (1-based active step, or 0 for none). |
| `ParallelReadsStarted`, `ParallelSubagentsStarted` | Parent launched a parallel read group or a pair of worker tasks. |
| `SubagentStarted`, `SubagentFinished` | Worker launch or report acceptance; `external` marks host backends, finish events include request and tool counts, and child tool details stay private. |
| `SemanticSummaryFinished` | Optional summary reservation outcome, duration, and separate usage (already included in the next total, with no history text). |
| `BudgetUpdated` | Cumulative usage after a router call or joined group, including holds, cache hits, nanodollar estimate, and overrun status (check `unconfirmed` and `cache_complete`). |
| `TurnFinished` | Closing status, Mint budget, and external counts after usage collection and autosave (closes open tool/child entries if an error skipped normal publication). |

The [event bus](../src/engine/runtime/event_bus.cpp) dispatches synchronously in registration order; listeners added mid-dispatch start on the next event. Passive listener exceptions increment `observer_errors` without stopping other listeners or the turn (use `TurnOptions::cancelled` to cancel; per-call rendering callbacks can still fail a turn).

Destroying a subscription or calling `reset()` prevents future calls, though an in-flight callback can still finish. When tearing down state borrowed from another thread, release any locks the callback needs and call `reset_and_wait()` (self-unsubscribing never blocks). Subscriptions may outlive the runtime.

Serial events fire right away; parallel workers buffer inference metadata until joined, then publish in launch order with one combined budget. Closing events include active holds even on failure. Runtime events leave out prompts, model text, credentials, endpoints, arguments, call IDs, tool results, plan labels, and error text; the CLI relies on trusted per-call callbacks for display text and paths.

### Recording a trace

[ExecutionTrace](../src/engine/runtime/include/runtime/execution_trace.h) stores a bounded history in memory. Keep it alive while subscribed, and copy a trace before eviction. See [CLI trace controls](cli.md#execution-traces) for timing and retention details.

```cpp
mint::ExecutionTrace history;
auto capture = runtime.subscribe(std::ref(history));
const auto result = runtime.ask(question);
if (const auto* trace = history.latest()) {
    for (const auto& event : trace->events)
        std::cout << event.sequence << "  " << event.elapsed.count() << " us\n";
}
```

## Planning and execution tracking

The CLI turns on `AgentConfig::planning` in every permission mode. For small edits Mint tells the model to plan mentally; for larger tasks or explicit plan requests, it can bundle `update_plan` with real tool work. Each update uses one tool slot, and updating the [working plan](../src/engine/core/plan.cpp) does not invalidate cached reads.

Repeated single calls or a lone planning call can attach a hint to batch independent work. When the [remaining budget](context.md#limits-per-question) gets tight, Mint suggests submitting (with verification enabled, it tries to leave two requests for a fix and resubmission). Hints ride on existing tool results without extra model calls or forced submissions.

```mermaid
sequenceDiagram
    participant M as Model
    participant A as Agent
    participant P as Working plan
    participant W as Workspace
    participant S as Session
    M->>A: update_plan and read_file
    A->>P: Validate and activate the first task
    A->>W: Read file
    W-->>A: Tool result
    A->>P: Record the outcome for task 1
    A-->>M: Replay calls and results in order
    M->>A: update_plan with revised statuses
    A->>P: Carry forward counts by exact label
    A-->>M: Plan progress
    alt Valid final answer
        A->>S: Commit exchange and updated plan
    else Recoverable interruption after tool work
        A->>S: Keep progress separate from completed exchanges
    else Other failure
        A->>P: Discard the working copy
    end
```

Updates replace the full list with 1 to 8 unique single-line labels (up to 160 UTF-8 bytes each). Valid statuses are `pending`, `in_progress`, `completed`, and `blocked` (at most one active step; blocked steps require a shared explanation up to 320 bytes). Validation is atomic; reordering keeps counters on exact label matches while new labels start at zero.

The model sets statuses, while the harness tracks successful, failed (including validation errors and declined approvals), and reused tool results on the active step. Planning calls themselves are excluded, and final answers never mark open steps completed. Inspect the saved plan with `/plan` or clear it with `/plan clear` (using normal session revision checks).

If a tool fails on the active step, a later `update_plan` in the same batch cannot mark that exact label completed: Mint rejects the update, keeps existing counters, and returns the failure so the next reply can adjust after reading the evidence. Renamed steps are not inferred.

Unfinished plans go with the next question unless the history limit is zero. A new turn waits for a fresh plan update before counting new tool outcomes, and restoring a plan never runs anything.

### Plan mode

```mermaid
flowchart TD
    A["--plan or /plan on"] --> B[Read-only research]
    B --> C[Review proposal]
    C -->|Refine| B
    C -->|/plan off| D[Leave without execution]
    C -->|/plan approve| E[Execute with existing grants]
    E --> F[Check draft]
    F -->|Accepted| G[Save exchange]
    F -->|Eligible for one repair| E
    E -->|Recoverable interruption| H[Paused task]
    H -->|/continue| I[Inspect current state]
    I --> E
```

Launch with `mint --plan --edit --shell --session work` or run `/plan on` in chat. Launch flags decide what execution is allowed to ask for later. During research, [agent.cpp](../src/engine/agent/agent.cpp) builds a restricted registry containing only the four local read tools and `update_plan`, using it for dispatch as well so forged calls cannot reach edit, shell, delegation, or external handlers. Completion checks wait until execution.

Inspect the latest proposal with `/plan` and send follow-up prompts to refine it. `/plan approve` kicks off an execution turn with both the request and proposal (it never widens launch permissions, and edits or commands still need approval). `/plan off` leaves plan mode without running anything. Unanswered proposals survive a [session restart](sessions.md#saving-and-resuming-conversations).

Start `--plan` without hooks or external servers; in chat, `/plan on` requires command hooks to be off (it does not kill already-running servers). While researching, `/undo`, `/export`, and `/jobs run` are blocked. Named sessions continue saving conversations.

### Detecting stalled work

The [progress guard](../src/engine/agent/progress.cpp) compares ordered tool names and arguments without call IDs. After two identical batches with no new success or plan change, Mint nudges the model to try something else; a third identical batch stops before dispatch. An unchanged open plan triggers a reminder after three more batches. Notices travel on ordinary requests without adding inference calls, and batches made solely of reused results still switch to answer-only mode.

### Accepting an answer

`TurnOptions::validate_output` runs before verification. If a draft fails validation, `output_repair_attempts` controls the number of correction attempts within the existing request budget. Embedded hosts default to zero. The CLI allows one correction for `--output-schema`. Refusals and exhausted limits stop correction.

Hosts can attach a fixed verification command through `AgentConfig::verification`. [Verification](../src/engine/agent/verification.cpp) runs through the normal hook, registry, cancellation and event path, clearing cached reads even on failure. `Step::feedback_kind` distinguishes a schema correction, a verification failure and a user update. Only a failed check opens a verification repair window. The first valid draft still has to pass the configured check, even after a schema correction. A recheck requires a successful corrective action after that failure.

With `--verify auto`, multiple candidates require an interactive terminal or a configured verification ID from trusted settings. Without a terminal Mint reports candidate IDs before reading the piped question. Pass `--verify COMMAND` to choose a specific command.

[Context building](../src/adapters/providers/common/context.cpp) replays a rejected draft and local feedback as an assistant/user pair followed by any repair tool calls, keeping call ordering intact without inventing a call ID. Rejected drafts and diagnostics stay out of session history. See [command policy](workspace.md#checking-a-task-before-completion) and [loopback tests](../tests/integration/workspace/verification_cli_test.py).

## Local read scheduling

In execution mode with `--edit` or `--verify` and at least two tool slots left, the CLI adds [`read_files`](../src/engine/agent/read_batch.cpp) so a model can grab the first page of up to eight named files in one call. Each path still counts as a separate `read_file` for limits, hooks, project rules, events, and plan counters. Results come back in request order (including per-file errors) sharing 16 KiB of page text; use `read_file` for longer reads.

The [read scheduler](../src/engine/tools/read_scheduler.cpp) inspects consecutive calls up to [`MINT_MAX_PARALLEL_READS`](context.md#configuring-limits) (set to `1` for serial execution):

1. Only read-only tools with `ToolSpec::parallel` overlap; planning, delegation, writes, commands, and unknown tools end the group and wait for earlier workers to finish.
2. Defaults are normalized, cache hits are resolved, and distinct valid misses run on workers. With fewer than two runnable jobs, Mint runs the first call normally and rechecks the rest.
3. Each worker writes to its own slot; starts fire before launch and results publish after joining, both in model order. If an earlier duplicate fails, the later call still runs. Each search keeps its own scan limit.
4. The caller polls cancellation and trips a shared stop flag; unexpected exceptions stop siblings before rethrowing (blocked syscalls can delay shutdown).

## Read-only delegation

Pass `--delegate` to allow read-only investigations. The default limit is two per question. Set `MINT_MAX_SUBAGENTS` or `max_subagents` in the user configuration to a value from 1 to 8. Add `--parallel-subagents` to run eligible calls together. Check [roles and rates](providers.md#configuring-subagents) before sending a prompt.

### Durable investigations

With `--durable --delegate`, `delegate_task` accepts a stable `id` and an array of earlier worker IDs in `depends_on`. A null ID requests an automatic name. IDs are case-sensitive and contain 1–32 ASCII letters, digits, hyphens or underscores. The original task is limited to 2,048 UTF-8 bytes and the report to 4,096. Separate invocations can use different provider call IDs.

To reuse a completed report, keep the same worker ID, task, ordered dependencies, agent profile and editing mode. Two profiles given the same question receive separate automatic IDs. Use a new explicit ID after changing a profile. The session stores the profile name and a fingerprint of its source, instructions, tools, step limit and mode. When a profile changes or disappears, Mint discards its old report and derived reports before sending the next request. Reports from older snapshots that lack identity information require a fresh investigation.

For example, a parent with at least three worker slots can request these investigations in order.

```json
[
  {"id":"parser","task":"Trace parser boundaries","depends_on":[]},
  {"id":"tests","task":"Find coverage gaps","depends_on":[]},
  {"id":"review","task":"Compare the two findings","depends_on":["parser","tests"]}
]
```

The [scheduler](../src/engine/agent/subagent.cpp) can run the first two together. The third receives only its requested reports as untrusted evidence after both have completed. Unknown, duplicate and forward dependencies are rejected. Rebinding a worker ID to different work fails. A completed report can be stale after a file change. Recheck current files and choose a new ID for fresh investigation. A reused report consumes the parent's tool call but no new worker request or child slot. Existing budget and hook checks still apply.

In this mode an `update_plan` step can use a worker ID as its `owner`. A read-only investigation must finish before its step can complete. During execution, `/tasks` shows live numeric IDs and states. `/cancel ID` targets only that running worker. Numeric IDs are scoped to one turn and differ from the stable names stored for [recovery](sessions.md#durable-tasks).

With [parallel edits](#parallel-worker-edits), the parent can explicitly request completion for a step whose owner is `staged`. That step stays unfinished in live events and recovery snapshots until the combined edits pass approval and any configured verification. Only completion requests in the latest valid plan apply. A rejection, cancellation or rollback leaves the steps unfinished. After a restart the parent must request completion again. See the [worker plan tests](../tests/integration/agent/worker_plan_test.py).

```mermaid
sequenceDiagram
    participant P as Parent
    participant B as Shared budget
    participant C as Child
    participant M as Child provider
    participant R as Parent provider
    P->>B: Count the entire parent tool batch
    P->>C: Pass a single task and remaining limits
    loop At most three child requests
        C->>B: Reserve input, output and estimated cost
        C->>M: Isolated question and child replay
        M-->>C: Read calls or report
        C->>B: Reconcile reported usage
    end
    C-->>P: Bounded report and local counters
    P->>B: Check remaining limits
    P->>R: Parent replay with the report as a tool result
```

The [scheduler](../src/engine/agent/subagent.cpp) validates tasks up to 2,048 UTF-8 bytes and assigns launch IDs. Each [native worker](../src/engine/agent/backend.cpp) gets its own session, context window, call IDs, and tool cache while sharing the project root, initial rules, router, cancellation source, and budget. Workers never see the parent transcript, plan, or approval callbacks.

Under `--delegate` only explicitly delegatable read-only tools reach a worker (`list_files`, `find_files`, `search`, and `read_file`). A delegation counts as one result on the parent plan, and only the final report (capped at 4 KiB with a UTF-8-safe truncation marker) enters parent replay as untrusted evidence.

After charging the parent batch, serial delegation needs three remaining requests and one tool call; each worker can use at most three requests and six calls, leaving one request slot for the parent's answer. With verification enabled, Mint first caps available steps at the forecast and reserves two extra requests and two tool slots for repair and recheck (during a repair, it keeps one corrective action and the answer). Invalid tasks or tight limits return local tool errors; provider errors and budget overruns stop the turn.

### Parallel worker edits

`--edit --delegate-edit` enables native delegation and concurrent scheduling. The parent model receives project reads, planning and delegation. Its final text submission starts host acceptance. Workers receive local file discovery and private `read_file`, `edit_file`, `apply_edits` and `create_file` tools. They have no command execution, approval, external tool or nested delegation handlers. Plan mode remains read-only.

1. [Drafts](../src/adapters/workspace/editing/worker_drafts.cpp) pin each editable file on first access, including dirty and untracked text. A worker reads its own changes over this shared baseline. Search and listing use the live project and exclude private drafts. A dependent worker receives prerequisite reports only. The project tree, Git index and branch stay untouched during drafting.
2. [Merge](../src/adapters/workspace/editing/worker_merge.cpp) uses line ranges in the original file. Identical changes coalesce. Independent ranges can compose, including adjacent replacements. Conflicting replacements, ambiguous ranges and different creations of the same path reject the batch. A failed or cancelled delegation also prevents publication.
3. A configured `stop` hook reviews the parent answer while edits are private. A revision keeps the drafts in memory. A final rejection discards them without seeking approval or running the host check. After the answer passes, [publication](../src/adapters/workspace/editing/worker_batch.cpp) validates every path, version and preview. The parent runs pre-tool hooks on staged operations and obtains approval for each merged file under the normal edit rules. It rechecks every baseline after approval. The host publishes files individually with the existing edit journal and checks the resulting file identities.
4. When configured, `--shell --verify COMMAND` runs once against the combined files. A failed check, cancellation or write failure triggers reverse-order rollback. A later external change blocks rollback of that file and is reported by path. Successful publication creates a single checkpoint for changed files. The host buffers final answer text until acceptance. See [interruption limits](sessions.md#interrupted-worker-merges).

The default turn budget in this mode is 16 requests and 32 calls. Explicit settings and environment limits take precedence. Each writer can use at most six requests and twelve calls within the shared budget. The draft store retains up to 128 files and 32 MiB across baselines and variants, with 4 MiB per file. Publication also obeys the [checkpoint limits](sessions.md#file-checkpoints). The CLI can combine this mode with `--worktree NAME` for a separate Git checkout from HEAD. Worker isolation alone uses private in-memory file versions.

### Agent backends

The CLI uses Mint's native backend, while embedding hosts can supply an [AgentBackend](../src/engine/agent/include/agent/backend.h) to take over a whole investigation. The [offline example](../tests/embedding/backend.cpp) plugs in a `SymbolIndex` alongside a scripted primary provider.

```mermaid
flowchart LR
    Parent[Parent agent] --> Scheduler[Validate task and allocate limits]
    Scheduler --> Native[Mint backend]
    Scheduler --> Host[Host backend]
    Native --> Loop[Isolated agent and delegated reads]
    Loop --> Router[Mint model router]
    Router --> Loop
    Loop --> Report[Bounded report]
    Host --> Report
    Report --> Parent
```

```cpp
mint::AgentBackends backends{};
backends[0] = std::make_shared<SymbolIndex>();
mint::ModelRouter models(std::move(primary), nullptr, {}, 8192);
mint::AgentRuntime runtime({}, std::move(models), {.delegation = true}, {}, std::move(backends));
const auto result = runtime.ask("Which header declares AgentRuntime?");
```

Empty slots use Mint's native loop; serial mode reuses slot zero, while `parallel_subagents` maps the first and second valid launches to slots zero and one even when run serially. Supply one child provider per native slot in launch order (extra providers for external slots fail construction).

| Two configured slots | Native child providers | Scheduling |
| --- | ---: | --- |
| Mint and Mint | 2 | Eligible for parallel admission with a shared API budget. |
| Mint and host, in either order | 1 | Serial. A single native worker cannot join a two-provider reservation barrier. |
| Host and host | 0 | Eligible for parallel execution when both backends opt in via `supports_parallel()`; otherwise serial. |

Local `preflight()` runs before the first parent inference. Backends receive an `AgentTask` with task text, launch ID, parallel flag, request/call caps, read width, and a cancellation callback valid only during `run()`. Poll cancellation, join all threads before returning, and enforce read-only access and external spend inside the host (in-process backends run with host privileges). Mint checks reported counts after return: a valid `AgentReport` needs nonblank text, at least one request, and counts within the limits. Missing/excess counts, exceptions, or cancellation stop the turn with no fallback; the scheduler validates each report before joining so a failure signals the sibling.

Reported counts consume remaining steps and calls, though only Mint provider calls show up in `last_usage()->budget`. `TurnResult::external` and `TurnFinished::external` track scheduled tasks, accepted reports, and their reported counts separately (missing reports mean incomplete counts), and external token/dollar fees sit outside Mint's estimates.

### Concurrent investigations

The scheduler groups adjacent, valid `delegate_task` calls only when their parent hooks allow them. Group width is limited by the remaining child slots, parallel read width, available tools and budget. Each parallel worker needs at least two request slots and one tool slot after reserving the parent's final answer and any verification allowance. Invalid tasks consume no child ID. A parent reply can contain multiple groups separated by local tools.

Each native group has a distinct first-reservation barrier. The [model router](../src/engine/inference/model_router.cpp) identifies the group from the launch ID and slot, settles earlier workers exactly once and divides the remaining budget among the new slots. This also applies when a single serial worker precedes a parallel group in the same reply. Providers for slots beyond the two configured routes are isolated clones, alternating between the two routes. External backends keep their two-slot contract.

```mermaid
sequenceDiagram
    participant P as Parent
    participant A as Child 1
    participant B as Child 2
    P->>P: Count all batch calls and leave one request for synthesis
    par Independent preparation
        P->>A: First task and first share
        A->>A: Serialize context and check budget
    and
        P->>B: Second task and second share
        B->>B: Serialize context and check budget
    end
    Note over A,B: Both first requests must fit before either reservation commits
    par Isolated inference and reads
        A->>A: Use provider 1 and local tool cache
    and
        B->>B: Use provider 2 and local tool cache
    end
    B-->>P: Report 2 in its own slot
    A-->>P: Report 1 in its own slot
    P->>P: Join workers and publish results in call order
    P->>P: Merge charges before the next inference or usage display
```

- [subagent.cpp](../src/engine/agent/subagent.cpp) divides requests, tool calls and read width evenly after reserving the parent's final slot. Earlier slots receive the remainder. Delegated tools must be thread-safe, and model callbacks must handle distinct child IDs concurrently.
- [worker_group.cpp](../src/engine/core/worker_group.cpp) joins all children before propagating exceptions. [task_board.cpp](../src/engine/agent/task_board.cpp) tracks ownership so hosts can call `active_tasks()` or `cancel_task(id)` on one worker. Startup failures release unstarted claims.
- Native children split remaining input, output and cost balances into private shares. Every active worker must pass first-request checks before any sends. Cancelling a child removes only its own slot from this barrier. Surviving workers retain their original shares. Targeted cancellation preserves native request and tool counts already consumed.
- The parent merges each ledger once, including unconfirmed holds after failure. Sent requests can still be billed if a sibling fails, and failed groups never emit partial replay or plan updates.

## Failure handling

| Condition | Behavior |
| --- | --- |
| Unknown tool, bad argument type/range, or unreadable file | Return an error under the original call ID and keep running the other calls. |
| Arguments fail JSON object parsing, missing name/ID, or duplicate call ID | Stop before running the batch; earlier completed batches stay finished. |
| Batch exceeds remaining tool budget | Reject the whole batch before executing any call. |
| Model requests tools in answer-only mode | Stop without running new tools and keep prior session history. |
| API error, incomplete stream, or empty final text | Report the error without adding a completed exchange (some interruptions save a separate [task record](sessions.md#continuing-an-interrupted-task)). |

See [runtime unit tests](../tests/unit/engine/runtime) for listener teardown, budgets, and cancellation; [agent unit tests](../tests/unit/engine/agent) for ordering and scheduling; and [integration tests](../tests/integration/agent) for CLI planning and delegation.
