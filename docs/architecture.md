# Mint architecture

Mint runs an agent loop in C++20. The model proposes tool calls; Mint validates each batch, checks permissions and budget, runs allowed tools, and sends results back in call order. The CLI is one host of that loop.

| Follow a question through Mint | Implementation entry point |
| --- | --- |
| [Parse input, handle commands and render results](cli.md) | [Application startup](../src/app/application.cpp) and [CLI turn](../src/cli/turn.cpp) |
| [Run a turn, observe events or delegate work](runtime.md) | [AgentRuntime](../src/engine/runtime/agent_runtime.cpp) and [Agent](../src/engine/agent/agent.cpp) |
| [Choose a model and encode a request](providers.md) | [ModelRouter](../src/engine/inference/model_router.cpp) and [provider assembly](../src/adapters/providers/provider_config.cpp) |
| [Reserve spend and manage conversation history](context.md) | [TurnBudget](../src/engine/inference/budget.cpp) and [compaction](../src/engine/runtime/compaction.cpp) |
| [Read files, approve edits or run commands](workspace.md) | [ToolRegistry](../src/engine/tools/tool_registry.cpp) and [workspace tools](../src/adapters/workspace_tools/workspace_tools.cpp) |
| [Save a conversation or recover interrupted edits](sessions.md) | [Session lifecycle](../src/engine/runtime/session_lifecycle.cpp) and [SessionStore](../src/adapters/session/session_store.cpp) |
| [Build a host, select adapters or run tests](development.md) | [Build options](../cmake/MintOptions.cmake) and [embedding examples](../tests/embedding) |

The [turn builder](../src/engine/agent/turn_builder.cpp) assembles input and available tools. The [execution loop](../src/engine/agent/agent.cpp) requests a reply, dispatches [tool batches](../src/engine/agent/tool_dispatch.cpp) and validates the final answer. Its state lasts for a single question. The [settings adapter](../src/adapters/settings) reads rules and the [application](../src/app/permissions.cpp) manages temporary grants. The [protocol adapter](../src/adapters/protocol) parses requests and encodes events for the [JSONL server](protocol.md).

The [command registry](../src/cli/commands/registry.cpp) supplies command identifiers, descriptions, completion hints and plan restrictions to the dispatcher and editor. The [model controller](../src/cli/commands/model_controller.h) owns catalog caches, favorites, recent picks and route changes. It [resolves the effort](../src/cli/commands/reasoning.cpp) before switching and saves a new choice only after the route change succeeds. The provider adapter supplies [per-model controls](../src/adapters/providers/catalog/reasoning_profile.cpp). [Turn controls](../src/cli/input/turn_input.h) poll only on the terminal owner thread. [Presentation](../src/cli/output/display.cpp) and [full-screen terminal handling](../src/cli/terminal/screen.cpp) remain outside the engine.

Adapters keep protocol handling separate from user-facing behavior. The [snapshot codec](../src/adapters/session/snapshot_codec.cpp) maps sessions to disk records. The [LSP channel](../src/adapters/lsp/channel.cpp) transports messages while [documents](../src/adapters/lsp/document.cpp) track versions and diagnostics. The [MCP channel](../src/adapters/mcp/channel.cpp) and [schema reader](../src/adapters/mcp/tool_schema.cpp) support tool discovery.

## Module map

Arrows show the main CMake dependencies, grouped by role. Only the [application target](../src/app) combines the CLI with concrete adapters.

```mermaid
flowchart TD
    app["app · mint"] --> cli["cli · mint_cli"]
    app --> adapters["adapters · providers, settings, session, workspace, workspace tools, MCP, LSP"]
    cli --> protocol["adapters · JSONL protocol"]
    protocol --> runtime
    app --> runtime["engine · runtime"]
    app --> agent["agent"]
    app --> logging["infra · logging"]
    cli --> runtime
    cli --> logging
    runtime --> agent
    runtime --> inference["inference"]
    runtime --> session["session_api and checkpoints"]
    agent --> tools["tools"]
    adapters --> tools
    adapters --> inference
    adapters --> session
    adapters --> io["infra · transport, stdio, platform"]
    tools --> core["core"]
    inference --> core
    session --> core
```

### Application and CLI

[Startup](cli.md#application-and-cli) picks the configured services and wires up [tool handlers](../src/app/tools.cpp) and [workspace bindings](../src/app/workspace_host.cpp). The CLI reaches model settings through [ModelService](../src/engine/inference/include/inference/model_catalog.h) and local operations through [WorkspaceHost](../src/cli/include/cli/host.h).

Slash commands and model tools share the same permission flags: undo approval is bound only with `--edit`, and job execution only with `--shell`. Each action still asks for confirmation, and the terminal display shows which modes are active.

### Engine dependencies

[The engine](runtime.md#engine-dependencies) works with an in-memory session and a host-supplied model. A [Provider](../src/engine/inference/include/inference/provider.h) handles one inference call, an [AgentBackend](runtime.md#agent-backends) runs an entire investigation, and a [SessionRepository](../src/engine/session_api/include/session_api/session_repository.h) persists conversation state.

Usage is reported in tokens and [integer nanodollars](../src/engine/inference/include/inference/budget.h). The CLI rounds amounts for display (`src/cli/output/budget.cpp`) and labels model routes (`src/cli/output/catalog.cpp`), so embedding hosts can read exact numbers directly without parsing terminal text.

### Adapter dependencies

The [workspace tool adapter](../src/adapters/workspace_tools) provides tool schemas and base instructions. HTTP-enabled builds link `mint_transport` for web fetching. Planning, delegation, and turn limits are chosen by the [application](../src/app/tools.cpp).

The diagram below traces calls between adapter components. For instance, [discovery](../src/adapters/providers/catalog) can query an account before Mint chooses a model, and the selected protocol decides how responses are decoded.

```mermaid
flowchart TD
    subgraph Providers
        profiles[Provider assembly] --> config[Route and budget settings]
        profiles --> catalog[Discovery and metadata]
        profiles --> protocols[Responses, Chat Completions, Messages, Gemini]
        config --> common[Common protocol helpers]
        catalog --> common
        protocols --> common
    end
    subgraph Workspace
        workspace[Workspace] --> process[Commands, jobs and Git]
        workspace --> edits[Editing and recovery]
        workspace --> context[Project context]
        context --> files[File access]
        edits --> files
    end
    common --> transport[HTTP and SSE]
    catalog --> transport
    process --> platform[Platform child process support]
    clients[MCP and LSP] --> stdio[Stdio streams]
    stdio --> platform
```

### Infrastructure dependencies

The [infrastructure libraries](../src/infra) isolate native APIs and I/O behind private CMake dependencies. The event stream parser also builds without HTTP, and stdio clients fall back to a stub on platforms without process spawning.

```mermaid
flowchart LR
    transport[mint_transport] -->|HTTP| curl[libcurl]
    transport -->|HTTP cancellation| core[mint_core]
    stdio[mint_stdio] -->|Process cancellation| core
    stdio -->|Child processes| platform[mint_platform]
    logging[mint_logging] -->|Environment paths| platform
    logging -->|Log sinks| spdlog[spdlog]
    platform -->|POSIX processes| threads[Threads]
```

## One question, two tool calls

Suppose you ask how the version numbers in `a.txt` and `b.txt` compare, and the model requests both files in a single reply.

```mermaid
sequenceDiagram
    participant C as CLI
    participant R as AgentRuntime
    participant A as Agent
    participant S as Session
    participant M as Model adapter
    participant T as ToolRegistry
    participant W as Workspace
    C->>R: ask(question, options, events)
    R->>R: Check the named session revision
    R->>A: ask(session, question, options, events)
    A->>S: Read recent successful exchanges
    A->>T: describe()
    A->>M: Turn with question, history, instructions, and tool definitions
    M-->>A: ModelReply with text, calls a and b, and replay data
    A->>A: Check request budget, batch size, and call IDs
    A->>T: Group eligible reads and normalize arguments
    par Read a
        T->>W: read_file(a.txt)
        W-->>T: Result slot a
    and Read b
        T->>W: read_file(b.txt)
        W-->>T: Result slot b
    end
    T-->>A: Join workers and return a, then b
    A->>M: Replay the reply once, then append results a and b
    M-->>A: Final answer
    A->>S: Save the question and final answer
    A-->>R: Return the answer
    R->>R: Collect usage and autosave named sessions
    R-->>C: Return turn status, answer and error
```

This turn takes two model requests and two local tool calls. The [read scheduler](runtime.md#local-read-scheduling) can run both reads in parallel, and [protocol replay](providers.md#requests-and-replay) sends the first reply once followed by both results. The [budget](context.md#limits-per-question) charges both requests, while [session history](sessions.md) keeps only the question and final answer.

## Tests

The [scheduler test](../tests/unit/engine/agent/scheduler_test.cpp) checks read ordering, and the [CLI scenario](../tests/integration/agent/parallel_cli_test.py) checks the same flow against a loopback provider with budget limits. To step through a turn offline, run the [host example](development.md#build-the-core). See [test selection](development.md#tests) for other modules.
