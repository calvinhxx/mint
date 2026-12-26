<h1 align="center">Mint</h1>

<p align="center">
  MIT 开源协议的原生 C++20 命令行编程助手——默认只读、权限可控、可嵌入，直连 OpenAI、Anthropic、Google Gemini 与本地模型。
</p>

<p align="center">
  <a href="https://github.com/calvinhxx/mint/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/calvinhxx/mint/actions/workflows/ci.yml/badge.svg"></a>
  <a href="LICENSE"><img alt="MIT License" src="https://img.shields.io/badge/license-MIT-111827.svg"></a>
  <img alt="Platform" src="https://img.shields.io/badge/platform-macOS%20%7C%20Linux%20%7C%20Windows-111827.svg">
  <img alt="C++20" src="https://img.shields.io/badge/C%2B%2B-20-00599C.svg">
  <img alt="CMake" src="https://img.shields.io/badge/CMake-3.25%2B-064F8C.svg">
  <img alt="vcpkg" src="https://img.shields.io/badge/deps-vcpkg-00599C.svg">
</p>

<p align="center">
  <strong><a href="#快速开始">快速开始</a></strong>
  ·
  <a href="#常用场景">常用场景</a>
  ·
  <a href="#配置与模型">配置与模型</a>
  ·
  <a href="#从源码构建与嵌入">从源码构建与嵌入</a>
  ·
  <a href="#文档">完整文档</a>
</p>

Mint 用原生 C++20 编写，可在 macOS、Linux 与 Windows 上直接运行，也支持将零外部依赖的核心引擎嵌入其他 C++ 项目：

- **默认只读，权限显式可控** — 启动默认只能读取代码；写文件（`--edit`）和执行命令（`--shell`）按需开启，支持逐次确认、路径/命令规则、沙箱隔离与随时 `/undo` 撤销。
- **直连主流模型与本地服务** — 原生支持 OpenAI、Anthropic、Google Gemini、Ollama 及 OpenAI 兼容网关，支持流式输出、推理强度调节与费用预算上限。
- **面向真实开发流的交互体验** — 支持全屏 TUI（`--tui`）、运行中纠偏（`/steer`）与排队（`/queue`）、`@文件` 引用、图片/PDF 附件、Git 审查与工作树隔离。
- **规划、长任务与多代理协作** — 支持先规划后执行（`--plan`）、跨进程断点续跑（`--durable`）、并行只读调查（`--delegate`）与草稿合并改代码（`--delegate-edit`）。
- **开放扩展与自动化集成** — 原生接入 MCP、LSP、Hooks、Skills 与自定义 Agent，提供 JSONL / JSON-RPC 2.0 服务模式（`--serve`）。

## 快速开始

### 1. 构建

需要 C++20 编译器、CMake 3.25+ 与 [vcpkg](https://learn.microsoft.com/zh-cn/vcpkg/get_started/get-started)（已设置 `VCPKG_ROOT`）。以 Apple Silicon Mac 为例（其他平台见[从源码构建与嵌入](#从源码构建与嵌入)）：

```sh
cmake --preset vcpkg-osx-release
cmake --build --preset vcpkg-osx-release --parallel
export PATH="$PWD/build/vcpkg-osx-release:$PATH"
```

### 2. 配置 API 密钥

```sh
export OPENAI_API_KEY="your-key"
```

也可以启动 Mint 后直接输入 `/connect openai keychain`（支持 `openai`、`anthropic`、`google`）把密钥安全写入系统凭据存储，无需在环境变量中明文保存。

### 3. 开始使用

```sh
mint                                   # 进入交互模式（默认只读）
mint --tui                             # 进入全屏交互界面
mint "这个项目从哪里启动？"              # 单次提问
git diff | mint "帮我审查这些改动"       # 结合管道输入提问
```

## 常用场景

### 模式速查

| 场景 | 命令 |
|---|---|
| 只读代码问答 | `mint` |
| 全屏交互界面 | `mint --tui` |
| 修改代码并自动跑检查 | `mint --edit --shell --verify auto` |
| 先生成计划，批准后再执行 | `mint --plan --edit --shell` |
| CI 非交互规则模式 | `mint --edit --shell --permission-mode rules --json --auto-session "任务"` |
| 在独立 Git 分支与工作树中修改 | `mint --worktree fix --edit` |
| 供编辑器或脚本调用的服务模式 | `mint serve`（或 `mint --serve`，支持 JSONL / JSON-RPC 2.0） |

常用裸子命令：`doctor [network]`、`models`、`review [preview] [BASE]`、`sessions`、`skills`、`agents`、`checks`、`serve`、`task-status`。

### 交互常用指令

| 指令 | 作用 |
|---|---|
| `/model` / `/providers` | 切换服务商与模型（加 `--keep-chat` 可保留当前对话历史） |
| `/reasoning [LEVEL]` | 查看或调整推理强度，按服务商和模型分别记住 |
| `/permissions [edit\|shell on\|off\|mode ...]` | 查看权限或实时开关编辑/命令权限与审批模式 |
| `/diff` / `/undo` | 查看改动差异并确认撤销（需输入 `undo`） |
| `/steer TEXT` / `/queue TEXT` | 执行中纠偏当前任务或排队下一条问题（另有 `/pause`、`/go`、`/cancel`） |
| `/preview TEXT` | 在发送前本地预览 `@文件` 引用、附件与当前模型 |
| `/timeline` / `/view tools` | 按轮次查看问答与变更，或展开工具调用卡片 |
| `/init` | 分析仓库结构并生成或更新 `AGENTS.md` |
| `/save NAME` / `/resume [NAME]` | 保存或恢复命名会话 |

### 长任务与多代理

需要跨进程断点续跑时，给任务指定会话名并加上 `--durable`：

```sh
mint --durable --session audit --delegate --parallel-subagents "分别检查启动过程和配置加载"
mint --resume audit --task-status --json
mint --resume audit --continue --delegate --parallel-subagents
```

希望两个子代理在独立草稿中并行改代码、合并后统一验收与审阅时，使用 `--delegate-edit`：

```sh
mint --edit --delegate-edit --durable --session fix --shell --verify auto "并行修改解析器和回归测试"
mint --resume fix --continue --edit --delegate-edit --shell --verify auto
```

> `--durable` 与 `--auto-session` 会将对话及中间记录以明文保存在本地，敏感项目请按需开启。`delete_file`、`move_file` 与 Shell 改动不在文件撤销检查点范围内。

## 配置与模型

### 支持的模型服务商

| `--provider` | 密钥变量 | 模型变量 | 端点变量 |
|---|---|---|---|
| `openai`（默认） | `OPENAI_API_KEY` | `OPENAI_MODEL` | `OPENAI_BASE_URL`（可选） |
| `anthropic` | `ANTHROPIC_API_KEY` | `ANTHROPIC_MODEL` | `ANTHROPIC_BASE_URL`（可选） |
| `google` | `GEMINI_API_KEY` | `GEMINI_MODEL` | `GEMINI_BASE_URL`（可选） |
| `ollama` | 无需（本地回环） | `OLLAMA_MODEL` | `OLLAMA_BASE_URL`（默认 `http://127.0.0.1:11434/v1`） |
| `openai-compatible` | `MINT_COMPAT_API_KEY` | `MINT_COMPAT_MODEL` | `MINT_COMPAT_BASE_URL`（必填） |
| `openai-chat` | `MINT_CHAT_API_KEY` | `MINT_CHAT_MODEL` | `MINT_CHAT_BASE_URL`（必填） |

使用 `mint doctor` 检查本地配置与沙箱状态，`mint doctor network` 验证端点连通性。

### 配置文件

所有配置均支持 JSONC 注释与尾逗号，优先级统一为：**命令行参数 > 环境变量 > 配置文件 > 默认值**。

| 文件 | 作用 |
|---|---|
| `~/.mint/config.json` | 默认服务商与模型、推理强度、费用/Token 预算、联网策略、沙箱与重试次数（禁止写入密钥或 `edit`/`shell` 授权） |
| `~/.mint/settings.json` | 全局权限规则、Skills、MCP/LSP 服务、Hooks 与默认检查命令 |
| `.mint/settings.json` | 项目级配置；涉及放行规则、外部服务、Hooks 或验证命令时需传 `--trust-project` 启用 |

`~/.mint/config.json` 最小示例：

```jsonc
{
  "provider": "openai",
  "model": "gpt-5.4-mini",
  "reasoning_effort": "medium",
  "sandbox": "workspace-write",
  "web": { "mode": "auto", "max_searches": 2 },
  "turn_usd": "0.50",
  "run_usd": "5.00"
}
```

交互内输入 `/config` 可随时查看每项参数的当前取值与生效来源。

## 从源码构建与嵌入

### 平台预设

| 平台 | Release 预设 | Debug 预设 |
|---|---|---|
| Apple Silicon Mac | `vcpkg-osx-release` | `vcpkg-osx` |
| Intel Mac 或 Rosetta | `vcpkg-osx-x64-release` | `vcpkg-osx-x64` |
| Linux x64 | `vcpkg-linux-release` | `vcpkg-linux` |
| Linux ARM64 | `vcpkg-linux-arm64-release` | `vcpkg-linux-arm64` |
| Windows x64 | `vcpkg-windows-release` | `vcpkg-windows` |
| Windows ARM64 | `vcpkg-windows-arm64-release` | `vcpkg-windows-arm64` |

安装到本地目录：

```sh
cmake --install build/vcpkg-osx-release --prefix "$HOME/.local"
```

### 嵌入 C++ 核心库

只需嵌入无外部依赖的核心引擎时，使用 `core` 预设（`MINT_BUILD_CLI=OFF`）：

```sh
cmake --preset core
cmake --build --preset core --parallel
```

完整构建选项、升级回滚、沙箱平台差异与 C++ 嵌入示例见[构建、嵌入与测试](docs/development.md)。

## 文档

| 目标 | 入口 |
|---|---|
| 命令行参数、快捷键、联网与预算 | [CLI 用法](docs/cli.md) |
| 模型服务商、本地模型与连通性诊断 | [服务与模型](docs/providers.md) |
| 文件编辑、Shell、沙箱、MCP/LSP 与 Hooks | [工作区与权限](docs/workspace.md) |
| 命名会话、中断续跑与选择性撤销 | [会话与撤销](docs/sessions.md) |
| `AGENTS.md`、上下文压缩与费用上限 | [上下文与预算](docs/context.md) |
| JSONL / JSON-RPC 2.0 服务协议 | [服务协议](docs/protocol.md) |
| 多平台构建、C++ 嵌入与测试 | [构建、嵌入与测试](docs/development.md) |
| 架构、运行时 API 与工具对比 | [架构](docs/architecture.md) · [运行时](docs/runtime.md) · [对比](docs/cli-comparison.md) |

## 许可证

Mint 基于 [MIT License](LICENSE) 开源。
