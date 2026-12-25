# Budgets and conversation context

[Architecture](architecture.md) · [Model rates](providers.md#model-discovery-capabilities-and-pricing) · [Session storage](sessions.md)

Use `/usage` for the last question, `/budget` for the current process, and `/context` for the active model window; all three stay local. Cached tokens still count against the context window, and worker input can add cost without showing up in the next parent prompt.

## Limits per question

The parent agent, native workers, final answer, and any automatic semantic summary share one [turn budget](../src/engine/inference/budget.cpp). The last allowed request must produce an answer. Every tool call in a batch counts separately, including validation failures and reused results; a batch over the limit is rejected as a whole. Once no tool slots remain, Mint asks for an answer from existing evidence.

With [`--verify`](workspace.md#checking-a-task-before-completion), Mint holds back one tool slot before sharing the rest with workers, and a repair holds back a second slot for the recheck. Failed drafts, repair calls, and the final answer all share the same request, token, and cost caps.

During editing or verification, Mint estimates how many requests like the latest settled parent request still fit, taking the tightest bound from remaining input, output, turn cost, and run balance. It counts active holds and worker usage, prices the full prompt without cache discounts, and applies the matching long-context tier. Without a usable measurement, scheduling falls back to remaining step count. This estimate guides [planning and delegation](runtime.md#local-read-scheduling); each actual request still reserves its own allowance.

[Web search](cli.md#web-search) uses an ordinary tool slot per call. Successful queries reuse the turn's tool cache, including variants with extra spaces. Each distinct outbound attempt counts against a separate search limit before transmission, even on failure. A denial or a cache hit uses no search allowance. Mint does not retry a search automatically. It pauses searches on HTTP 429 using the retry delay or 30 seconds by default.

Before sending a search, Mint checks that the shared token and dollar balance can still cover minimum framing and output for another model response. Actual admission uses the full request including results and can still fail if that request does not fit. The keyless search backend has no separate model charge.

### Configuring limits

| Variable | Default | Range or effect |
| --- | ---: | --- |
| `MINT_TURN_USD` | 0.15 | Positive USD amount up to 1,000 (up to nine decimal places) |
| `MINT_RUN_USD` | Unset | Cumulative USD cap for one process, 0 to 1,000 (up to nine decimal places) |
| `MINT_TURN_INPUT_TOKENS` | 100000 | 1 to 100,000,000, including cache hits |
| `MINT_TURN_OUTPUT_TOKENS` | 8192 | 16 to 100,000,000 across all requests |
| `MINT_MAX_OUTPUT_TOKENS` | 4096 | 16 to 1,000,000 per request |
| `MINT_MAX_STEPS` | 8 | 1 to 64 model requests, including the answer |
| `MINT_MAX_CALLS` | 16 | 0 to 256 tool calls, including errors and reused results |
| `MINT_MAX_WEB_SEARCHES` | 2 | 0 to 8 outbound searches, subject to the tool limit |
| `MINT_MAX_PARALLEL_READS` | 4 | 1 to 8 concurrent local reads |
| `MINT_SUMMARY_USD` | 0.01 | Extra cap per semantic summary, 0 to 1,000 USD (0 disables paid summaries) |
| `MINT_CONTEXT_TOKENS` | Automatic | Model window ceiling, 1,024 to 1,000,000,000 tokens |
| `MINT_CONTEXT_BYTES` | Automatic | Soft JSON size target per request, 4,096 to 16,777,216 bytes (fallback 65,536) |

You can also put these defaults in [user configuration](cli.md#user-configuration). [Budget parsing](../src/adapters/providers/config/budget_config.cpp) rejects out-of-range counts and extra decimal places. For custom endpoints, set [`MINT_PRICE_PER_MTOK`](providers.md#model-discovery-capabilities-and-pricing) before asking a question.

The active agent's `max_steps` can reduce the configured request limit. The tighter limit covers the answer, delegated requests, revisions and automatic semantic summaries. A worker profile can further reduce its own share. A context-length rejection uses a request slot. Mint compacts and retries at most once, only if another slot remains.

### Token and cost accounting

Output such as `Reserved Output 4096` means Mint is still holding that output allowance for an in-flight or unconfirmed request; `Confirmed est.` reflects provider-reported counts at the configured rates. Both are local estimates, so use the provider's own billing controls for hard account caps.

1. Reserve before sending: serialize history, tool definitions, replay data, and results, estimating ASCII bytes at ~3 bytes per token (`(ascii + 2) / 3`) and non-ASCII bytes at 1 token per byte plus 256 for framing at the higher of the input and cache-write rates (when priced; `MINT_ALLOW_UNPRICED=1` skips USD charges while keeping token caps). Output is capped at the smallest limit across model, request, remaining tokens, and affordable cost; if fewer than 16 output tokens fit, Mint stops locally.
2. Settle from usage: on a complete reply, consistent reported counts replace the reservation. Cache hits count toward input and reasoning counts toward output; only verified cache reads receive discounts. Pricing tiers use estimated input before dispatch and reported input at settlement.
3. Keep holds when usage is missing: timeouts or incomplete reports leave unconfirmed amounts reserved. Partial counts can increase a hold or reveal an overrun, which stops further requests and tool calls. Later model switches never reprice earlier charges.

Across consecutive requests, [context.cpp](../src/adapters/providers/common/context.cpp) can reuse the previous settled input count (including cached tokens) plus one token per newly encoded byte and 256 for framing. If the provider count exceeded the previous byte count, Mint raises the estimate accordingly and never sends a separate token-counting call.

| Provider | Input used for the next reservation |
| --- | --- |
| `anthropic` | Ordinary input plus cache reads and writes; compares the final role sequence after merging historical text. |
| `google` | Full prompt including cached tokens, plus tool-use prompt tokens; matches the model URL and final `contents` sequence. |
| `openai-compatible` | Responses input total, including cached tokens. |
| `openai-chat` | Chat prompt total, including cached tokens (compared messages include the system message). |
| `openai` | Responses input total on the official endpoint; custom base URLs on this profile keep full byte estimates. |

Prefix reuse applies only on the same agent, turn, protocol, endpoint, and model when the new input extends the previous sequence cleanly. Changed instructions, tools, clipped results, incomplete usage, and summary calls fall back to the full byte estimate, and changed generation parameters are charged in full. Dropping tools for an answer-only gateway request gives no credit against new content.

[Usage reconciliation](../src/adapters/providers/common/usage.cpp) cross-checks input, output, and total counts: reads plus writes lower-bound input, reasoning lower-bounds output, a total plus one side bounds the other, and a total alone bounds input using the reserved output cap. For [streamed Chat Completions](../src/adapters/providers/openai_chat/chat_stream.cpp), only consistent usage at or after the finish reason settles a completed reply, though earlier counts can still raise a hold or flag an overrun.

In [Anthropic Messages](../src/adapters/providers/anthropic/anthropic.cpp), input totals add ordinary input, cache reads, and cache creation. Null fields in [stream updates](../src/adapters/providers/anthropic/anthropic_stream.cpp) keep earlier values, and five-minute write breakdowns can fill a missing write total when no one-hour writes occurred. A complete report with valid output can settle output independently even if input fields are missing, and uncached summaries can settle from ordinary input and output alone. Invalid or decreasing counters never release a hold.

### Gemini billing

Mint sets one [output cap](https://aistudio.google.com/docs/thinking?generate-content=true#token-limits) in `generationConfig.maxOutputTokens`. [Gemini usage](../src/adapters/providers/google/gemini_usage.cpp) counts `candidatesTokenCount + thoughtsTokenCount` as output, so a reply that spends its whole budget thinking still costs money; truncated function calls never run.

The [reported prompt total](https://ai.google.dev/api/generate-content) already includes `cachedContentTokenCount`. Mint prices only that subset at the read rate, adds `toolUsePromptTokenCount` to input, and picks the pricing tier from total input (for instance, built-in `gemini-3.1-pro-preview` rates step up above 200,000 input tokens). Check [Google's pricing page](https://ai.google.dev/gemini-api/docs/pricing) before overriding rates.

Mint creates no explicit cache resources and reserves uncached input at the higher of the input and write rates. On `gemini-4-*` and `gemini-helium`, it [opts out of new cache writes](https://aistudio.google.com/docs/caching?generate-content=true#opt-out-cache-writes) if the configured write rate is below 1.25x the input rate; existing cached reads stay discounted, and missing cache counts earn no discount. Streaming counts are cumulative, so only a complete reply with consistent prompt and total counts releases the reservation.

### Cumulative cost across turns

```sh
MINT_RUN_USD=0.50 mint
```

The [runtime](../src/engine/runtime/agent_runtime.cpp) caps each turn at the smaller of the per-turn limit and remaining process balance (`MINT_RUN_USD=0` allows only free routes). Embedding hosts can pass the sixth constructor argument in integer nanodollars.

Worker charges are rolled into the process ledger once per turn before autosave, even when saving fails. Timeouts, cancellations, and save errors never refund unconfirmed usage. Switching models, `/new`, `/clear`, `/fork`, and `/resume` keep the same ledger; each process has its own, so the cap does not coordinate across separate Mint processes.

### Two kinds of reuse

- Provider prompt caching: the OpenAI profile keeps instructions, tool definitions, and a permission-specific `prompt_cache_key` stable across steps when possible (dynamically discovered subdirectory rules attach to the latest step to avoid invalidating historical prefixes). Anthropic Messages places static `ephemeral` breakpoints on `system[0]` and the final tool definition alongside top-level `cache_control`. No profile assumes a cache hit before sending.
- Tool result reuse: the [registry](../src/engine/tools/tool_registry.cpp) compares normalized arguments after applying defaults. Repeating a successful reusable call returns a short reference under the new call ID (different line ranges count as distinct). Writes and commands clear cached reads before running even if they fail, failed reads can be retried, and each new question starts with an empty cache.

## Project guidance and history selection

Run `mint --instructions src/cli/turn.cpp` at the Mint root to preview the rule chain offline, or pass `mint --scope src/cli` to preload a subtree. For that path, the [resolver](../src/engine/agent/project_context.cpp) optionally loads global `~/.mint/AGENTS.md` (when safe and present) followed by per-directory `AGENTS.md` (falling back to `CLAUDE.md` per directory) along `src/AGENTS.md` and `src/cli/AGENTS.md` in order, skipping missing or blank files. Deeper rules apply only inside their own subtree, and Mint never walks above the launch directory.

| Command | Effect |
| --- | --- |
| `/instructions`, `/instructions show [PATH]` | Check sources and normalized sizes, or preview contents without changing scope. |
| `/instructions scope PATH` | Set the initial rule chain for future questions (`.` resets it). The workspace root does not change. |
| `/instructions off`, `/instructions on` | Turn automatic attachment off or back on (`--no-project-instructions` starts with it off). Normal file reads still work. |
| `/context keep N` | Replay only the newest 0 to 4,096 complete pairs and pause automatic archiving, summary replay, and semantic generation (0 also hides the previous plan). |
| `/context reset` | Go back to automatic history selection and the chosen summary mode. |

These settings last for the process across chat switches. Each question creates a fresh resolver; native agents share the first lookup for every directory (including misses) and collect their own rules in tool-call order.

- Successful `list_files`, `find_files`, `read_file`, and `search` calls load the chain for their target path on the next request. Paths inside outputs or shell commands never trigger scans.
- If an edit discovers unseen rules, Mint stops the write so the model can review them and submit a fresh edit (which still needs approval). A read in the same batch does not count as having seen those rules.
- Rules are sent as user context. They cannot grant tools, widen permissions, or raise budgets, and they may appear in saved answers, so keep secrets out of them.

The reader rejects symlinks, non-regular files, invalid UTF-8, and unsafe control characters. Each file has a 16 KiB raw limit (leading UTF-8 BOM stripped, line endings normalized), and both a single chain and an agent's active rules have a 32 KiB normalized limit. Serialized budgets also count path labels, framing, and escaping. Bad initial rules block the first call; a later rule error stops the turn before the next inference or affected edit.

Embedded hosts can pass a root string in `TurnOptions::project_instructions`, or pass `project_rules` plus a thread-safe `resolve_project` callback. Tools opt in via `ToolSpec::target` and a required string parameter named `path`.

## Model window and occupancy

The [context policy](../src/engine/inference/context_policy.cpp) pulls limits from provider metadata, public records, and built-in defaults. `MINT_CONTEXT_TOKENS` can lower a known ceiling; if only an input limit is known, Mint uses it directly, and if neither is known it falls back to a labeled 32,768-token window.

The output reserve follows model and request caps and usually stays within one quarter of a known window. Remaining input space is also bounded by the model's input limit. With an 8,192-token window and a 4,096-token output cap, the reserve is 2,048 and usable input is 6,144, triggering archiving at about 4,916 tokens toward a target of 3,072.

After a successful answer, Mint starts from the first confirmed main input (including cached tokens) and adds the visible answer plus any history temporarily omitted from that request without double-counting the temporary summary. Missing counts fall back to roughly one token per three UTF-8 bytes plus four tokens per message. Later tool replay and worker calls affect spend separately.

Once occupancy reaches 80% of usable input, Mint archives the oldest complete pairs together toward 50%, always keeping the newest exchange. After a prior batch, it holds off if fewer than three pairs would retire and estimated savings stay under one eighth of capacity. Switching models recalculates the window; the [storage guard](sessions.md#saving-and-resuming-conversations) handles disk size separately even under a manual history limit.

## Rolling conversation summary

Under context pressure after a successful answer, [Session](../src/engine/core/session.cpp) folds older exchanges into a local [extractive summary](../src/engine/core/summary.cpp). Only user questions and final answers feed it; tool outputs, reasoning, project rules, and worker reports appear only if quoted in the conversation.

The extractor scans English and Chinese sentences outside fenced code blocks and favors corrections, constraints, decisions, goals, unfinished work, paths, and results. It keeps up to three excerpts per message (320 UTF-8 bytes each), deduplicates exact matches per speaker using the latest attribution, and ranks by importance, recency, and initial goal. Before display, lines return to chronological order within a 32-entry, 4,096-byte cap. Updates mix existing entries with new excerpts instead of re-summarizing old summaries.

Because selection is heuristic, it can drop implicit constraints or keep outdated ones. Providers label excerpts as historical user-level data so later corrections and the current request win, and never place them in system instructions. Local extraction makes zero model calls, though replaying excerpts still consumes input tokens and can alter the cache prefix.

`/context summary` shows stored excerpts and any model note locally, while `/context forget` clears both and keeps unarchived pairs and the plan. Named sessions save candidate changes under the usual revision check so a failed save leaves the original summary intact. Embedded callers can turn off archive replay with `TurnOptions::include_summary`, and a reduced manual history limit disables it too.

### Manual compaction

```text
/context compact preview
/context compact
/context summary
```

The [preview](../src/cli/commands/context_commands.cpp) estimates savings and reports whether a semantic call is eligible without contacting a model. With at least two complete exchanges, [manual compaction](../src/engine/runtime/compaction.cpp) archives everything except the newest pair. In semantic mode it can spend one request under a separate budget bounded by the run balance (shown in `/budget`), using normal revision and save checks for named sessions.

### Optional semantic summaries

```sh
MINT_RUN_USD=0.50 MINT_SUMMARY_USD=0.002 mint --summary semantic --session review
```

Switch with `/context mode semantic` or `/context mode local` for the current process; set a [user default](cli.md#user-configuration) or pass the flag again to persist across restarts.

1. Automatic summaries run only after a successful answer and a pressure-triggered archive batch. Worker charges are settled first, remaining requests and named-session revisions are checked, and a stale revision skips the call.
2. The [summary builder](../src/engine/runtime/semantic_summary.cpp) packs prior notes, attributed excerpts, and retiring exchanges into roughly 4,096 JSON-escaped bytes (keeping the head, tail, and ranked excerpts). It excludes live tools, rules, and the newest exchange, though older history may already contain sensitive text.
3. The main provider gets one non-streaming request with no tools or retries, capped by remaining turn/run limits, `MINT_SUMMARY_USD`, 16,384 input tokens (including framing), and 512 output tokens. Its cost is already counted inside turn and run totals.
4. Failures, cancellations, refusals, or malformed notes keep the main answer, new local excerpts, and the previous valid note (missing usage stays reserved). Valid notes cap at 2,048 UTF-8 bytes with an archive cutoff. Replay prioritizes local excerpts and includes the model note only when it fits whole.

## Request compaction

The [context window](../src/adapters/providers/common/context.cpp) compacts a per-adapter copy of each request using the full serialized JSON size (escaping, tool schemas, prior model output, and the latest tool batch) without extra model calls.

```mermaid
flowchart TD
    A[Build request with prior compaction decisions] --> B{Within target and available budget?}
    B -->|Yes| I[Fit ranked summary excerpts into remaining bytes]
    B -->|No| C[Shorten eligible tool results, oldest first]
    C --> D{Still too large?}
    D -->|No| I
    D -->|Yes| E[Omit complete history pairs as needed]
    E --> I
    I --> F[Reserve for serialized request and output]
    F -->|Fits hard limits| G[Send one request]
    F -->|Over budget| H[Stop locally]
```

1. `TurnBudget::input_room()` computes the available input space without charging it, keeping active holds and leaving room for at least 16 output tokens (minus 256 bytes for framing). A measured prefix is used only if it fits whole, and both the model window and optional `MINT_CONTEXT_BYTES` (4,096 to 16,777,216; fallback 65,536) bound the target.
2. Project guidance, the current question, provider replay items, tool call IDs and order, the latest tool batch, and full results referenced by that batch are all protected. Existing excerpts stay fixed for the rest of the question.
3. Older tool outputs over 576 bytes are trimmed to 256 bytes from each end on UTF-8 boundaries, recording the omitted byte count. Failed commands keep their failure marker and exit status. `Turn::forget_result` evicts trimmed reads from the turn cache so a fresh call can fetch the full text again.
4. If the request is still too large, Mint drops oldest historical tool traces first and then omits complete user/assistant pairs as needed, folding each omitted pair into a request-local summary copy. A later question with a larger window can still replay the originals. On HTTP `context_length_exceeded` / `string_above_max_length`, the agent compacts history and oversized step outputs once and retries automatically.
5. Project guidance is attached once to the first retained user question (skipping any prior plan): separate text blocks in Responses and Messages, or a single prefixed string in Compatible Responses. Encoding overhead counts toward the target.
6. Remaining space holds one user message ahead of retained exchanges, packing complete summary lines by actual JSON-escaped byte cost (including labels, role, separators, and framing). If nothing fits and a recent pair was dropped, Mint inserts a short omission notice only if it fits. Optional context never evicts a full recent pair or inflates the request beyond its original size.
7. Anthropic Messages and Gemini merge adjacent historical text; if a saved plan sits first, it is prepended to the first user message as labeled history while preserving guidance, the current question, and tool replay blocks. Compatible Responses gateways receive omission notices as user text. Finally, Mint serializes and reserves the cost once; protected content can exceed the soft target, though hard input, output, and cost caps still apply. A new question resets temporary compaction decisions.

`/context` displays the last prepared main request alongside settings for the next turn. When prefix calibration fired, it also reports how many requests used a measured prefix and the last input reservation in tokens so you can compare against reported usage. Removed bytes exclude role merging and do not predict cache hits. See [reservation tests](../tests/unit/adapters/providers/input_reservation_test.cpp), [context integration tests](../tests/integration/context), and [budget tests](../tests/integration/agent/budget_test.py).
