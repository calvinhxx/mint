# Mint JSONL server

Start `mint --serve` in the project directory. Mint reads UTF-8 JSON objects from stdin, one per line, and writes newline-delimited records to stdout. There is no listening socket. To save a conversation, add `--session NAME` or reopen it with `--resume NAME`. Standard [provider configuration](providers.md) and [context and budget limits](context.md) apply. Each accepted question can incur API usage and send workspace context to the selected provider.

The server starts read-only by default. Launch with `--edit` or `--shell` to enable the corresponding tools and `--sandbox MODE` to select shell isolation. Configured hooks, external servers and attachments have their usual [side effects](workspace.md). A request cannot enable additional tools. The `prompt` field is a question, even when it starts with a slash.

The default [web policy](cli.md#reading-links) automatically reads links in the submitted prompt, independently of `expand_mentions`. Model-selected URLs and [web search](cli.md#web-search) require an explicit `--web` launch in server mode. Set `web.max_searches` to zero to disable search independently. Set `web.mode` to `off` when processing untrusted prompts.

## Client flow

1. Wait for `ready`, which reports the initial model, session name, retained exchanges, supported protocol versions, capabilities and permissions. Invalid launch options or configuration can cause an `error` and a nonzero exit before `ready`.
2. Write each request on its own line and flush stdin. Give every request a unique, non-empty string `id` for correlation. Mint echoes it as `request_id`. Anonymous asks are supported but cannot be targeted for cancellation.
3. Read stdout continuously, including while writing. Every record has `schema_version` 1. Live status, cancellation and errors can interleave with another request's events.
4. Use `result` to determine the outcome of a started turn. A setup failure can produce an `error` instead. A server process can exit successfully after individual requests failed.

In this example the client checks progress before cancelling the first question.

```jsonl
{"id":"a","method":"ask","prompt":"Locate the CLI entry point","stream":true}
{"id":"b","method":"ask","prompt":"Summarize the entry point"}
{"id":"s","method":"status","live":true}
{"id":"c","method":"cancel","target_id":"a"}
{"id":"barrier","method":"status"}
{"id":"bye","method":"shutdown"}
```

If `a` is still running, the live snapshot reports it as active and `b` as queued. Cancellation is cooperative. If `a` already finished, `c` returns an error and leaves `b` alone. The ordinary status request waits for both asks to settle.

## Version negotiation and capabilities

Version 1 clients can send commands immediately. New clients may send an explicit first request such as `{"id":"init","method":"initialize","versions":[2,1]}`. Wait for `initialized` with the chosen `schema_version` before sending work. If the offered versions have no match, Mint emits an `error` and waits for a compatible offer or shutdown. A later `initialize` after negotiation or regular work is rejected. Any request can specify `schema_version` to reject processing by an incompatible server.

`ready`, `initialized` and both forms of `status` report the same fields.

| Field | Meaning |
| --- | --- |
| `supported_versions` | Supported protocol versions, currently `[1]`. |
| `capabilities` | Protocol methods, streaming, live status, approval RPC and limits on waiting requests, line bytes and attachments. |
| `permissions.mode` | Launch policy `ask`, `auto-edit` or `yolo`. Deny rules always apply. |
| `permissions.edit`, `permissions.shell` | Each tool class is `off`, `ask` or `auto`. Rules and temporary grants can resolve individual actions. Plan mode disables both classes. |
| `permissions.sandbox`, `permissions.web`, `permissions.search`, `permissions.plan_only` | Shell policy, URL policy, search availability and planning state. |
| `permissions.granted_files`, `permissions.granted_commands`, `permissions.granted_jobs` | Counts of scoped session grants. Live queries use the last settled snapshot. |

## Responding to approval requests

When a file change or shell command needs confirmation, the server emits `approval_request` and waits for a decision. Show the user the `kind`, `target` and `preview` of the request. Use `approval_id` from that event when sending `approve`. The following client replies illustrate separate decisions.

```jsonl
{"id":"decision1","method":"approve","approval_id":"appr-1","decision":"allow_once"}
{"id":"decision2","method":"approve","approval_id":"appr-2","decision":"deny","reason":"Keep local changes"}
```

Use `allow_file` for the current file in this session, `allow_turn` for edits or the exact command during the current turn, and `allow_session` for all edits or the exact command in this session. These scopes follow the [terminal permission rules](workspace.md#file-permissions-and-review). An unknown approval ID or invalid decision leaves the request pending. Live status exposes `pending_approval_id` while waiting. A targeted cancellation, shutdown or EOF releases the wait without granting permission. Send a decision and wait for the result before closing stdin.

## Request methods

| Method | Fields | Result |
| --- | --- | --- |
| `initialize` | `versions` with 1 to 16 positive integers, as the first request. | `initialized` with the negotiated version, capabilities and permissions. |
| `approve` | `approval_id`, `decision`, optional denial `reason`. | `ok` acknowledges a matching approval decision. Wait for the original request's outcome. |
| `ask` | Required `prompt`. Optional `stream` (default false), `expand_mentions` (default true), `attachments` (up to four file paths). | [Runtime events](runtime.md#runtime-events), optional `text_delta` and `thinking_delta` previews, then `result` or a setup `error`. |
| `status` | No additional fields. | Ordered snapshot of model, session, exchanges, reasoning effort and thinking display. |
| `status` | `"live":true` | Last settled snapshot with `busy`, `active_request_id` (null for an anonymous or absent ask), `queued` and `cancelling`. Does not wait for the running turn. |
| `cancel` | Required `target_id` matching an active or queued ask. | `ok` acknowledges the cancellation request. A queued ask receives its own `error` before it starts, without sending a prompt. For active asks, wait for the target's terminal record, which can race the acknowledgement. |
| `rewind` | Optional positive integer `count` (default 1). | `ok` with retained exchange count and number rewound. Does not revert files. |
| `reset` | No additional fields. | `ok` after starting an empty anonymous conversation. Saved sessions remain on disk. |
| `shutdown` | No additional fields. | Stop accepting input, drain earlier requests, emit `ok` and exit. EOF also drains accepted requests. |

One worker executes regular requests in arrival order. At most 16 requests may wait behind it. A full queue rejects additional regular requests with an `error`. Live status, approval replies, cancellation and shutdown remain available. Send cancellation **before** shutdown or EOF. Cancelling cannot recall requests the provider already received or undo completed side effects.

Input lines are limited to 256 KiB. Duplicate top-level fields, malformed JSON, excessive nesting and invalid field types produce an error. The reader discards an oversized line through its newline and resumes on the next line. Clients should tolerate additional response fields and new event types.

See the [request parser](../src/adapters/protocol/request.cpp), [event encoder](../src/adapters/protocol/events.cpp), [server loop](../src/cli/serve.cpp) and [blocked-stream regression tests](../tests/integration/cli/serve_cli_test.py).
