# Providers and models

[Architecture](architecture.md) · [CLI defaults](cli.md#user-configuration) · [Budgets](context.md) · [Delegation](runtime.md#read-only-delegation)

## Selecting a provider

Run `mint --models` to check your routes and effective rates offline, or `mint --list-models --provider anthropic` to query an account catalog. Neither starts inference; only the catalog query touches the provider.

| Provider | Default model | Model variable | Base URL variable | Credential variable | Path appended to base |
| --- | --- | --- | --- | --- | --- |
| [openai](../src/adapters/providers/openai/openai.cpp) | `gpt-5.4-mini` | `OPENAI_MODEL` | `OPENAI_BASE_URL` | `OPENAI_API_KEY` | `/responses` |
| [openai-compatible](../src/adapters/providers/openai/openai.cpp) | Required | `MINT_COMPAT_MODEL` | `MINT_COMPAT_BASE_URL` | `MINT_COMPAT_API_KEY` | `/responses` |
| [openai-chat](../src/adapters/providers/openai_chat/chat_completions.cpp) | Required | `MINT_CHAT_MODEL` | `MINT_CHAT_BASE_URL` | `MINT_CHAT_API_KEY` | `/chat/completions` |
| [ollama](../src/adapters/providers/openai_chat/chat_completions.cpp) | Required | `OLLAMA_MODEL` | `OLLAMA_BASE_URL` | `OLLAMA_API_KEY` (optional for free loopback) | `/chat/completions` |
| [anthropic](../src/adapters/providers/anthropic/anthropic.cpp) | `claude-sonnet-5-5` | `ANTHROPIC_MODEL` | `ANTHROPIC_BASE_URL` | `ANTHROPIC_API_KEY` | `/v1/messages` |
| [google](../src/adapters/providers/google/gemini.cpp) | `gemini-3.1-flash-lite` | `GEMINI_MODEL` | `GEMINI_BASE_URL` | `GEMINI_API_KEY` | `/models/{id}:generateContent` |

[Route selection](../src/adapters/providers/config/routes.cpp) defaults to `openai`. Official base URLs are `https://api.openai.com/v1`, `https://api.anthropic.com`, and `https://generativelanguage.googleapis.com/v1beta`; omit the trailing inference path when setting a base URL. Use `--provider` or `MINT_PROVIDER` for the protocol and `--model` or the provider's model variable for the model. A model ID or custom URL alone does not switch protocols.

`--list-models` and inference share the same [user defaults](cli.md#user-configuration) for matching profiles. In chat, `/models refresh` updates the account catalog and public metadata while keeping startup defaults from `config.json`. Standalone `--sync-models` updates only public metadata and ignores `config.json`.

### Google Gemini

Export `GEMINI_API_KEY`; Mint sends it in the `x-goog-api-key` header to the [Gemini Developer API](https://ai.google.dev/api/generate-content). Pass a bare model ID without the `models/` prefix:

```sh
mint --provider google --models
mint --provider google --list-models
MINT_TURN_USD=0.02 MINT_RUN_USD=0.02 mint --provider google "Find the CLI entry point"
```

The first command stays offline, the second lists account models, and the third runs a budgeted read-only query. The adapter supports text and function calls, streams interactive turns via `streamGenerateContent?alt=sse`, preserves [thought signatures](https://ai.google.dev/gemini-api/docs/generate-content/thought-signatures) on their original parts for same-turn tool replay, and hides generated thoughts from final answers. See [Gemini billing](context.md#gemini-billing) for output caps and caching.

### Gateways and local models

Use `openai-compatible` for Responses gateways (with tool calls and replay) and `openai-chat` for Chat Completions gateways. Each needs its own base URL, model ID, and rate:

```sh
MINT_COMPAT_BASE_URL=http://127.0.0.1:8080/v1 MINT_PRICE_PER_MTOK=0,0,0 \
  mint --provider openai-compatible --model local-model "Summarize this project"

MINT_CHAT_BASE_URL=http://127.0.0.1:11434/v1 MINT_PRICE_PER_MTOK=0,0,0 \
  mint --provider openai-chat --model local-model "Find the entry point"
```

Zero rates (`0,0,0`) work only on loopback hosts (`127.0.0.1`, `[::1]`, or `localhost`). Mint omits API keys for free loopback routes, while token, request, and tool caps still apply. For proxies in front of paid endpoints, configure real rates and a separate key; compatible gateways never inherit `OPENAI_API_KEY` or OpenAI prices.

If a gateway reports complete usage, pick its explicit protocol (`openai-compatible` or `openai-chat`) to enable [measured input reservations](context.md#token-and-cost-accounting). Setting only `OPENAI_BASE_URL` on the `openai` profile keeps full byte estimates.

## Configuring subagents

Check a parent route and two [read-only workers](runtime.md#read-only-delegation) offline with `--models`, then replace `--models` with a question to run:

```sh
mint --provider openai --delegate --parallel-subagents \
  --subagent-provider google --subagent-model gemini-3.1-flash-lite \
  --subagent2-provider anthropic --subagent2-model claude-haiku-5-5 --models
```

| Setting | First worker | Second worker |
| --- | --- | --- |
| Provider | `--subagent-provider`, `MINT_SUBAGENT_PROVIDER` | `--subagent2-provider`, `MINT_SUBAGENT2_PROVIDER` |
| Model | `--subagent-model`, `MINT_SUBAGENT_MODEL` | `--subagent2-model`, `MINT_SUBAGENT2_MODEL` |
| Base | `MINT_SUBAGENT_BASE_URL` | `MINT_SUBAGENT2_BASE_URL` |
| Credential | `MINT_SUBAGENT_API_KEY` | `MINT_SUBAGENT2_API_KEY` |
| Rate | `MINT_SUBAGENT_PRICE_PER_MTOK` | `MINT_SUBAGENT2_PRICE_PER_MTOK` |

The first worker defaults to the main route; the second requires parallel delegation and defaults to the first. Switching profiles pulls defaults from the matching main provider if configured. Overriding a paid endpoint requires its own key (URL comparison strips trailing slashes and checks the full path), and changing the model or base URL triggers a fresh price lookup.

[Provider assembly](../src/adapters/providers/provider_config.cpp) validates every role before the first paid request. Each role gets its own HTTP client and context window, and failed requests never fall back to another provider.

```mermaid
flowchart LR
    A[Agent loop] --> R{Turn.subagent}
    R -->|false| P[Main provider]
    R -->|true| C[Child provider selected by launch ID]
    P --> H[Main context and HTTP client]
    C --> I[Child context and HTTP client]
    P --> B[Shared turn budget]
    C --> B
    H --> M[Main API, e.g. Responses]
    I --> N[Child API, e.g. Messages]
```

## Model discovery, capabilities and pricing

The [model registry](../src/adapters/providers/include/providers/model_registry.h) handles three separate questions:

1. Which IDs the account exposes: [discovery](../src/adapters/providers/catalog/model_discovery.cpp) sends authenticated GETs to `/models` (or `/v1/models` on Anthropic), skipping auth on free loopback routes. It needs no initial model or rate, drops invalid or duplicate IDs, and sends no prompts or code.
2. Whether Mint can use an ID: [capability checks](../src/adapters/providers/catalog/model_capabilities.cpp) merge provider metadata with known specs, using public metadata to fill gaps and taking the lower overlapping token limit. The picker hides known incompatibilities (no tool support or under 16 output tokens), while `tools unknown` stays selectable.
3. What rate to reserve: explicit and inherited rates take precedence over [built-in estimates](../src/adapters/providers/catalog/model_pricing.cpp) and Models.dev (used only on matching official profiles and base URLs). Account listings never set prices, and unknown paid rates block inference unless `MINT_ALLOW_UNPRICED=1` is set with no explicit USD cap (`MINT_RUN_USD`/`MINT_TURN_USD`), in which case requests run as `unpriced` under token limits only.

`MINT_PRICE_PER_MTOK` accepts USD per million tokens as `input,cached_read,output[,cache_write]` (for example `1,0.1,3,1.25`; omitting the fourth field bills cache writes at the input rate). [Validation](../src/adapters/providers/config/budget_config.cpp) allows up to three decimal places, requires positive input and output rates, and keeps read rates between zero and input. The override stays active after switching models.

The [catalog formatter](../src/cli/output/catalog.cpp) prints where each rate came from and flags fixed overrides from `MINT_PRICE_PER_MTOK` or `config.json`. Only when an exact record is missing can a dated OpenAI snapshot inherit family metadata (for example `Models.dev via gpt-5.4`, keeping the requested snapshot ID); an invalid exact record stays unpriced. Verify estimates with `mint --models --model MODEL_ID`.

Discovery caps pages at 2 MiB, with a 4-second connect timeout and 8-second total timeout. `has_more` maps `last_id` to `after_id`; [Google discovery](https://ai.google.dev/api/models) maps `nextPageToken` to `pageToken` and filters to models supporting `generateContent`. Redirects and response links are ignored. Missing or repeated cursors, more than 16 pages, or more than 2,048 valid IDs fail the lookup, keeping any prior in-memory catalog untouched.

### Public model metadata

After a successful listing on an official OpenAI, Anthropic, or Google endpoint, Mint can fetch [Models.dev v1](https://models.dev/api.json) in a separate GET that sends no API keys, model IDs, account list, or conversation data. Public records only enrich matching entries; they never add account models, change endpoints, or grant access. `mint --sync-models` refreshes the snapshot on its own without an API key.

| `MINT_MODELS_DEV` | Behavior |
| --- | --- |
| `auto` (default) | Reuses `$MINT_HOME/cache/models.dev.json` (default `~/.mint/cache/models.dev.json`) for 24 hours; official listings refresh stale or missing caches. |
| `off` | Disables public metadata and `--sync-models`. Account discovery keeps working. |
| Absolute file path | Reads a local v1 JSON snapshot (forced refresh reloads it). Missing or bad files fail configuration. |

Startup, `--models`, and direct model selection work offline from the loaded snapshot even if stale. Downloads allow 4 seconds to connect and 12 seconds total. The [parser](../src/adapters/providers/catalog/models_dev.cpp) accepts up to 16 MiB and 4,096 records across OpenAI, Anthropic, and Google, requiring usable OpenAI and Anthropic rates (and preserving Google coverage when present). Download failures keep existing metadata; [cache write](../src/adapters/providers/catalog/models_dev_cache.cpp) failures leave the old file on disk while keeping the new snapshot in memory.

## Switching models in chat

Run `/providers` to see local configuration, each cached model count and the last endpoint check in this process. `catalog=unchecked` means no list has been loaded. `HEAD=reached` means the endpoint responded to a separate `/doctor network` probe. Neither check proves model access. Listing providers makes no network request and never reads a stored Keychain item.

`/connect google` shows the environment variable names for Gemini. Set credentials in the shell that launches Mint and restart the process. If only Gemini is configured, use `mint --provider google --doctor` to check that route or `/model google:` to browse models. Mint keeps the selected provider until you explicitly change it. An unsuccessful local diagnostic suggests other configured providers without sending them a prompt.

| Command | Behavior |
| --- | --- |
| `/model` | Choose a configured provider, favorite or recent model. With one provider and no configured favorites, open its model picker directly. |
| `/model google:` | Open only the Gemini catalog. Choosing a provider alone leaves the active route unchanged. |
| `/model google:gemini-3.1-flash-lite` | Select a specific provider and model offline. Changing providers starts a fresh chat by default. |
| `/model --keep-chat [PROVIDER:MODEL]` | Switch providers while carrying the current in-memory chat history, summary, and plan into a separate session. Durable mode assigns a new session ID automatically. |
| `/model NAME` | Select an ID on the current route offline. Use an explicit provider prefix if an ID itself begins with a provider name and a colon. |
| `/reasoning` | Choose a [reasoning effort](#reasoning-effort) for the current model. |
| `/reasoning show`, `/reasoning LEVEL` | Inspect the setting or set a supported level directly. |
| `/models` | Show the active routes and their estimated rates. |
| `/models list [PROVIDER]` | List every discovered ID and snapshot, including incompatible or unpriced models. Defaults to the current provider. |
| `/models refresh [PROVIDER]` | Refresh that provider's catalog and any applicable public metadata. |
| `/models favorites`, `/models recent` | Choose a favorite or one of the last six distinct model selections across runs. Selection by ID skips discovery. |
| `/models favorite`, `/models unfavorite` | Add the current model to `favorite_models` in the user configuration or remove it. |
| `/models default` | Save the current provider and model for future launches. |
| `/connect google env` | Load a missing Gemini key from Windows user environment variables for this interactive Mint run. |
| `/connect google keychain` | Explicitly open a hidden key prompt to save the official Gemini key in the system credential store (macOS Keychain, Windows Credential Manager, or Linux Secret Service). |
| `/disconnect google keychain` | Delete the stored official Gemini key and remove the provider from `keychain_providers`. |

[Model commands](../src/cli/commands/model_commands.cpp) contact only the selected provider for its catalog. Each provider has a separate five-minute in-memory cache. A failed refresh keeps the last successful list for that provider. The [picker](../src/cli/input/model_picker.cpp) filters for priced, compatible entries and groups dated snapshots under the base ID. Listing a model does not verify inference access.

If the connection fails before a successful listing, the interactive picker can suggest compatible models from built-in rates and local Models.dev metadata for the official OpenAI, Anthropic and Google endpoints. The offline list is unverified. Mint retries discovery next time. Use `/doctor network` to probe the active endpoint without credentials and `/models refresh PROVIDER` to retry. In WSL2, check `wslinfo --networking-mode` and `HTTPS_PROXY` if your Windows proxy listens only on loopback. [Mirrored networking](https://learn.microsoft.com/en-us/windows/wsl/networking#mirrored-mode-networking) with `autoProxy=true` in `.wslconfig` (or an explicit `HTTPS_PROXY`) allows WSL2 to reach that proxy through `127.0.0.1`.

Type space-separated search terms. Use the arrow keys to move and expand snapshots, `Enter` to select, and `Esc` or `Ctrl+C` to cancel. In line mode, choose a listed number or enter a model ID at the model prompt. Empty input or `0` cancels.

### Reasoning effort

After you pick a model, favorite or recent entry, press Enter to choose its reasoning effort when available. The asterisk marks the initial selection. The picker shows the model default when known. Press Esc or Ctrl+C to cancel the entire switch. In line mode type a number or the level name. Empty input cancels. A cancelled or failed switch preserves the active chat, model, effort and recent selections.

- `/reasoning` opens the same picker without changing models. Use `/reasoning show` to inspect the choice. The terminal header, `/status` and `/preview` also show it.
- `/reasoning default` leaves the effort parameter unset. `/reasoning off` explicitly requests disabled reasoning when supported. The remaining possible levels are `minimal`, `low`, `medium`, `high`, `xhigh` and `max`. Higher levels may increase token usage and latency.
- `/thinking on` and `--show-thinking` control the display of provider-supplied reasoning summaries independently. They do not set the effort.
- Direct switches such as `/model google:gemini-3.1-flash-lite` skip both menus and resolve the destination model's preference. Reselect a model after `/models refresh` to apply new catalog limits.

The [capability policy](../src/adapters/providers/catalog/reasoning_profile.cpp) combines the protocol, recognized model IDs and available provider metadata. `/models list` shows known levels. The automatic picker skips fixed models and unverified routes. For unverified models, `/reasoning` offers manual overrides with a warning. A gateway may reject them. Mint checks explicit levels against known restrictions before inference.

| Provider | How Mint sends a choice |
| --- | --- |
| [OpenAI Responses](https://developers.openai.com/api/docs/models/gpt-6-luna) | `reasoning.effort`. GPT-6 Luna accepts `off` (sent as `none`), `low`, `medium`, `high`, `xhigh` and `max`. |
| OpenAI Chat Completions | `reasoning_effort`. Tool support can further restrict the levels for a model. |
| [Gemini](https://ai.google.dev/gemini-api/docs/thinking) | `thinkingConfig.thinkingLevel` for supported newer models or `thinkingBudget` on older ones. |
| [Claude](https://platform.claude.com/docs/en/build-with-claude/effort) | Adaptive thinking with `output_config.effort` on supported models. Legacy models use a bounded token budget. |

A selection is saved under the exact provider and model ID in `$MINT_HOME/model-efforts.json`. The file contains only IDs and levels. A saved `default` explicitly selects the provider default. `--no-history` keeps choices in memory for this process. A failed write leaves the current choice active.

For the initial model, `mint --reasoning-effort high` overrides the saved choice for this launch without writing it. Otherwise Mint checks the model preference, then `MINT_REASONING_EFFORT`, then `reasoning_effort` in `config.json`. A missing or incompatible preference falls back to the model default when no compatible setting applies. The choice applies to the main model. Delegated agents and summary requests use their own defaults.

### Session and model preferences

**Switching providers.** By default, save an anonymous chat with `/save NAME` or discard it with `/new` first: changing providers starts an empty anonymous chat, clears pending attachments and leaves earlier named sessions tied to their original endpoint. Pass `/model --keep-chat [PROVIDER:MODEL]` to carry the current in-memory conversation, summary, and plan over to the new provider. The next request can include previous messages and tool traces. Pending attachments are cleared. The new session stays anonymous unless you use `--durable`, which saves the retained history under a new automatic ID. Earlier sessions stay isolated on their original endpoint. Project instructions and workspace tools remain available. The process spending limit and cumulative usage continue across switches. Switching models on the same route keeps the conversation, checkpoints and traces. Inherited workers follow the main route while pinned worker settings stay in effect.

**Persistent defaults.** In `$MINT_HOME/config.json` (normally `~/.mint/config.json`), set `provider` and `model` for startup. Environment variables and CLI flags take precedence. `favorite_models` takes up to 32 qualified IDs. A picker selection changes the active model without changing the startup default. The commands above update the configuration under a lock and preserve unrelated settings. A provider change with pinned endpoint or price overrides requires a manual configuration review.

Recent IDs are stored separately in `$MINT_HOME/recent-models.json`. Use `--no-history` to keep recent selections in memory only. Explicit changes to favorites and defaults remain available.

```json
{
  "provider": "google",
  "model": "gemini-3.1-flash-lite",
  "favorite_models": ["google:gemini-3.1-flash-lite", "openai:gpt-5.4-mini"]
}
```

### Optional system credential store

On Windows, a running terminal can miss a newly saved user environment variable. Mint checks for the variable without reading its value. When prompted, run `/connect openai env`, `/connect google env` or `/connect anthropic env` in Mint, then retry `/model`. Only that provider's official endpoint can use the imported key. The command leaves the process environment and configuration files unchanged. It cannot replace a process variable or an enabled credential store. For scripts, restart the parent terminal or supply the variable explicitly.

Run `/connect PROVIDER keychain` for `openai`, `google` or `anthropic` on the official endpoint. Enter a key only after the hidden prompt appears. Empty input cancels. A nonempty entry saves or replaces the matching credential in the platform backend:

- **macOS:** login Keychain (`Mint CLI provider key` service, provider key variable as account).
- **Windows:** Windows Credential Manager (`CRED_TYPE_GENERIC`, local machine persistence).
- **Linux:** Secret Service via `secret-tool` when `DBUS_SESSION_BUS_ADDRESS` is set.

The editor and history never receive this input. Keep keys out of slash command arguments and configuration files.

Mint records only provider names in `keychain_providers` in the user configuration and updates the in-memory provider catalog immediately, so `/connect PROVIDER keychain` and `/disconnect PROVIDER keychain` take effect without restarting Mint. Explicit environment variables take precedence. Credential lookup is opt-in and restricted to the matching official URL. Other endpoints and separate worker credentials use their own environment settings.

## Diagnostics and timeouts

`mint --doctor` and `/doctor` print build/terminal details, route checks, libcurl and TLS versions, and configured proxy variable names while hiding proxy values and credentials.

On Windows, Mint also reports an available local proxy for OpenAI, Google Gemini, Anthropic and Models.dev. Explicit proxy environment variables take priority. Otherwise, Mint can use one manual HTTP proxy configured in Windows at `127.0.0.1:PORT`, `localhost:PORT` or `[::1]:PORT`. Windows bypass patterns and `NO_PROXY` still apply. Mint skips automatic configuration scripts, custom provider hosts, local endpoints, MCP and web tools when resolving this fallback.

Run `mint --doctor network` or `/doctor network` to send a HEAD probe to the main base URL with no auth header, prompt, or redirects (4-second connect, 8-second total). Even HTTP 401 confirms reachability; verify keys and permissions separately.

Inference requests time out after 120 seconds (15 seconds to connect), though sockets can fail sooner. Errors report elapsed time separately from the limit plus the last connection stage when known. Response bodies cap at 16 MiB. Context-window overflow errors from OpenAI, Anthropic, Google Gemini, and compatible gateways are normalized into `ContextLengthExceeded` so the engine can automatically compact and retry once. Mint retries eligible transient failures within `MINT_MAX_RETRIES` (default 2, range 0 to 5). See the [HTTP provider](../src/adapters/providers/common/http_provider.cpp) for stream replay limits. Errors omit raw server response bodies.

## Requests and replay

The [HTTP provider](../src/adapters/providers/common/http_provider.cpp) signs bounded requests, [transfer.cpp](../src/infra/transport/http/transfer.cpp) enforces cancellation and byte caps, and every adapter shares [local argument validation](../src/adapters/providers/common/tool_json.cpp). The engine keeps one copy of each reply (including opaque reasoning blocks) for the active turn.

| Protocol | Tool replay | Answer-only request |
| --- | --- | --- |
| [OpenAI Responses](../src/adapters/providers/openai/openai.cpp) | Full output array, then `function_call_output` for each call ID | `tool_choice` set to `none` |
| [Compatible Responses](../src/adapters/providers/common/api.h) | Same call IDs and result order | Omit `tools` and `tool_choice` |
| [Chat Completions](../src/adapters/providers/openai_chat/chat_completions.cpp) | Assistant tool calls, then tool messages keyed by `tool_call_id` (keeping `reasoning_content` privately) | Omit tools |
| [Anthropic Messages](../src/adapters/providers/anthropic/anthropic.cpp) | Full assistant content, then a user message with ordered `tool_result` blocks (errors marked `is_error`) | Set `tool_choice.type` to `none` |
| [Google Gemini](../src/adapters/providers/google/gemini.cpp) | Original model parts followed by ordered `functionResponse` parts in one user message (echoing provider IDs when present) | Keep declarations and set `toolConfig.functionCallingConfig.mode` to `NONE` |

Both Responses profiles send `store: false` and `max_output_tokens`. The compatible profile drops `service_tier`, `include`, `prompt_cache_key`, `parallel_tool_calls`, and `strict`; on HTTP 400 or 422 from a custom OpenAI URL, Mint may suggest switching to it without retrying on its own. Messages accepts tool calls only with `tool_use` and a nonempty list, and truncated replies never dispatch tools.

## Live output and cancellation

Successful `text/event-stream` responses go through the [event stream decoder](../src/infra/transport/include/transport/event_stream.h), while plain JSON takes the buffered path on the same request. The decoder joins split UTF-8 and CRLF sequences, commits events on blank lines, and discards unterminated tails.

Responses requires `response.completed`, Chat Completions requests usage via `stream_options.include_usage` and assembles calls before validating, and Anthropic Messages merges cumulative usage across blocks until `message_stop`. Only a completed reply can yield tool calls or a final answer.

`Ctrl+C` trips a flag polled during transfers, between model/tool calls, and inside cancellable reads (blocked syscalls may wait before returning). Cancelled tools leave no cached result. One-shot mode exits with an error and chat returns to the prompt; cancellation cannot guarantee the remote provider stopped billing. See [usage accounting](context.md#token-and-cost-accounting).

See [provider tests](../tests/integration/providers) for wire formats, mixed routes, streaming, and TLS, and [model tests](../tests/integration/models) for discovery, pricing, diagnostics, and switching.
