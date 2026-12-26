# Mint

Mint 是一个用 C++20 编写的命令行编程助手，默认只读，直接调用 OpenAI、Anthropic、Google Gemini 等模型 API，也可作为 C++ 库嵌入其他项目。

## 快速开始

### 1. 构建

需要 C++20 编译器、CMake 3.25+ 和 [vcpkg](https://learn.microsoft.com/zh-cn/vcpkg/get_started/get-started)（已设置 `VCPKG_ROOT`）。以 Apple Silicon Mac 为例：

```sh
cmake --preset vcpkg-osx-release
cmake --build --preset vcpkg-osx-release --parallel
export PATH="$PWD/build/vcpkg-osx-release:$PATH"
```

Linux、Windows 预设、Debug 构建和无外部依赖的核心库见 [构建与测试](docs/development.md#build-the-cli)。需要长期使用时，可用 `cmake --install build/vcpkg-osx-release --prefix "$HOME/.local"` 安装。升级和回滚见 [安装与打包](docs/development.md#install-and-package-the-cli)。

**Windows 原生版**支持编辑和撤销、文件删除与移动、PowerShell 命令（自动优先探测 `pwsh.exe` / PowerShell 7，否则回退到 Windows PowerShell 5.1 并修复 `2>&1` 误报退出码 1）、重叠 I/O 管道、后台任务、Git 审阅与工作树、Hooks、MCP（含 npm `.cmd`/`.bat` 启动脚本安全解包）和 LSP，并已启用与 POSIX 对等的会话与检查点日志校验（`turn_journal` / `undo_journal` / `session_sync`）。Git 功能需要在 `PATH` 中找到 `git.exe`。

在项目根目录用 `mint checks`（或 `mint --checks`）查看可用检查，用 `mint agents`（或 `mint --agents`）查看自定义代理配置，再用 `mint --edit --shell --verify auto --session work` 开始任务。也支持裸子命令别名：`doctor [network]`、`models`、`review [preview] [BASE]`、`sessions`、`skills`、`agents`、`checks`、`serve`、`task-status`。默认需要确认文件预览和命令，输入 `run` 才会执行命令。重启后用 `mint --edit --resume work` 恢复，输入 `/diff` 查看改动或 `/undo` 预览撤销。确认撤销需要输入 `undo`。`delete_file`、`move_file` 与 Shell 对文件的改动不在文件撤销检查点范围内。

Windows 命令继承当前账户的文件和网络权限，要求 `--sandbox read-only` 或 `workspace-write` 时会拒绝执行。WSL2 Linux 支持 `bwrap` 沙箱，并在缺少 `bwrap` 时自动回退到 **Linux Landlock + seccomp** 沙箱（通过 `mint --doctor` 查看；注意 Landlock 的 `workspace-write` 无法像 `bwrap` 那样在可写根目录内单独将 `.git`/`.mint` 设为只读）。建议把 WSL2 项目和 `MINT_HOME` 放在 Linux 主目录下；访问未启用 `metadata` 的 `/mnt/c`、`/mnt/d` DrvFS 9p 挂载时，Mint 会自动向 Git 注入 `-c core.fileMode=false`，并在 `MINT_HOME` 权限报错时给出 DrvFS 迁移提示（Windows 工作区使用 CRLF 时仍可能因换行差异出现 `M`）。

### 2. 运行

在目标项目根目录设置 API 密钥并启动：

```sh
export OPENAI_API_KEY="your-key"
mint                             # 进入交互模式
mint "这个项目从哪里启动？"      # 单次提问
```

如果启动 Mint 的终端同时设置了 `OPENAI_API_KEY` 和 `GEMINI_API_KEY`，输入 `/providers` 检查识别结果，`/model` 依次选择服务商、模型和该模型可用的推理强度。按 Esc 取消会保留原来的模型和对话。`/model google:` 直接浏览 Gemini。默认切换服务商会开启空白对话，想保留原来的内容可先 `/save work`，或直接使用 `/model --keep-chat [PROVIDER:MODEL]` 将当前对话历史带入新服务商。新会话默认匿名，`--durable` 模式会自动分配新的会话 ID 并保存保留的历史。更多选项见 [服务与模型配置](docs/providers.md)。

Windows 用户环境变量刚设置好，已打开的终端可能还没继承。看到 Mint 的提示后，在 `mint>` 输入 `/connect openai env` 或 `/connect google env`，再用 `/model` 选模型。密钥只在本次运行中用于对应的官方端点。无需重新粘贴密钥。

输入 `/reasoning` 可以单独调整强度，`/reasoning show` 查看当前值。也可以直接输入 `/reasoning high` 或 `/reasoning default` 恢复模型默认值。Mint 按服务商和模型分别记住选择。无法确认可用档位时会跳过自动选档，仍可用 `/reasoning` 查看手动选项。参见[推理强度与兼容性](docs/providers.md#reasoning-effort)。

也可以在 macOS（Keychain）、Windows（凭据管理器）或 Linux（`secret-tool` / Secret Service，需 `DBUS_SESSION_BUS_ADDRESS`）上输入 `/connect google keychain`，等隐藏输入框出现后再输入密钥。只支持官方端点，凭据保存在系统凭据存储中并在当前会话立即生效；不再使用时可运行 `/disconnect google keychain` 即时移除。`/models favorite` 收藏当前模型，`/models default` 将它设为启动默认值。`config.json` 与 `settings.json` 均支持 JSONC 注释与尾逗号。命令行参数和环境变量优先。

## 常用能力

Mint 默认只读。写文件和执行命令需要在启动时显式开启。默认逐次询问，也可以设置临时授权。用 `/permissions` 检查当前权限，`/permissions reset` 清除临时授权。

用于 CI 时，可选择 `--permission-mode rules`。文件路径和完整命令必须精确匹配[允许规则](docs/workspace.md#non-interactive-rules)，其余操作直接拒绝。配合 `--json --auto-session`，可从最后一条 `result` 读取会话名 `session` 和已保存版本 `saved_revision`。

默认 `web=auto`。直接在 `mint>` 输入 `https://github.com/calvinhxx/Fluent-Qt 这是一个什么项目？`，Mint 会读取默认分支的 README，随第一次提问发给模型。仅讨论链接文本时，用反引号包住 URL。

模型主动请求访问网页时，终端会显示目标地址。输入 `y` 允许一次，`a` 允许本会话再次读取这些确切地址，直接回车则拒绝。想让所有链接都先询问，可在 `~/.mint/config.json` 中加入 `"web": {"mode": "ask"}`，设为 `off` 可关闭网页读取。重启后生效。详见[联网策略](docs/cli.md#reading-links)。

需要查新资料时可以直接问「查一下 Qt 最新版的 QWidget 文档，附上官方来源」。主代理可调用 `web_search`，终端会先显示准备发给 [Exa](https://exa.ai/mcp) 的搜索词。无需单独配置搜索密钥，服务有频率限制。每轮默认最多搜索 2 次，`/budget` 可看上轮用量。只想读链接时，把 `web.max_searches` 设为 `0`。详见[搜索与预算](docs/cli.md#web-search)。

```sh
mint --tui                       # 全屏交互，保留原有启动方式
mint --edit                      # 允许编辑文件
mint --shell                     # 允许执行命令
mint --web                       # 仅本次启动免确认搜索和读取公开网页
mint --plan --edit --shell       # 先生成计划，批准后再执行
mint --session work              # 保存会话，后续用 --resume work 恢复
mint --auto-session              # 自动命名并以明文保存，用 --resume-last 恢复最近的会话
mint --shell --verify auto       # 检测项目检查命令，有多个候选时可选择
mint --worktree fix --edit       # 在新分支 mint/fix 和相邻工作树中开始任务
```

### 可恢复的长任务和多代理

需要跨进程接着做时，给任务取一个会话名并开启 `--durable`。例如在 Windows PowerShell 或 WSL2 终端中运行

```sh
mint --durable --session audit --delegate --parallel-subagents "分别检查启动过程和配置加载，汇总两边的证据"
mint --resume audit --task-status --json
mint --resume audit --continue --delegate --parallel-subagents
```

第一条启动任务。第二条可在另一个终端离线查看进度，不需要 API 密钥。第三条用于中断后续跑。正常结束时，Mint 会清除本次恢复记录。执行中输入 `/tasks` 查看子任务编号，`/cancel 2` 只请求停止 2 号子任务，`/cancel` 取消整轮。

普通 `--delegate` 只允许子代理调查。恢复时主代理可以复用已完成的报告，再派发未完成的调查。重新启动时需要显式带上所需的 `--edit`、`--shell` 和原验收命令。关闭委派时模型只看到子任务编号、依赖和状态。

**注意** `--durable` 会把提问、计划、子任务内容和报告以明文写入本地会话。不想保留这些中间内容时可使用普通会话。存储位置、重复操作保护和恢复限制见[长任务恢复](docs/sessions.md#durable-tasks)。

### 多个代理并行改代码

在已有检查命令的项目里，可以让两个子代理分别改实现和测试，最后一起验收。

```sh
mint --edit --delegate-edit --durable --session fix --shell --verify auto "并行修改解析器和对应的回归测试，保留当前未提交的修改"
mint --resume fix --task-status --json
mint --resume fix --continue --edit --delegate-edit --shell --verify auto
```

`--delegate-edit` 已开启并行委派。子代理在各自的内存草稿里修改文件，主代理提交时按共同基线合并。相同改动只保留一份，同一文件不同位置可合并。遇到重叠、用户后续修改、取消或拒绝审批，整批停止。配置了 `--verify` 时，检查会读取合并后的真实文件；验收失败会回滚仍属于本次合并的文件，保留外部修改并报告冲突。成功后可在会话中用 `/diff` 和 `/undo` 统一审阅和撤销。

中断时先检查进度和磁盘。状态 `staged` 表示草稿尚未确认，重启后需要重新委派。强杀发生在实际写入或验收期间时，磁盘上可能已有部分修改。恢复时请核对检查点，并确保 `--verify auto` 选择原命令。详见[并行编辑与验收](docs/runtime.md#parallel-worker-edits)。

### 试一次从提问到审阅的流程

在项目根目录执行 `mint --tui --edit --auto-session`，按下面的顺序试用。

1. 用 `/preview 解释 @README.md` 检查引用的文件内容、当前模型和排队附件。这一步只读本地数据。确认后再输入实际问题。
2. 执行中用 `/steer 优先检查测试` 调整当前任务，用 `/queue 还需要哪些测试` 排下一轮。可用 `/pause`、`/go`、`/cancel` 控制进度。
3. 输入 `/view tools` 展开带 `[R]`/`[W]`/`[X]` 权限徽章与参数摘要的调用卡片，全屏状态栏会实时显示输入/输出 Token、缓存命中率与费用。`/changes all` 查看各检查点的文件差异。用 `/changes comment` 给文件或变更块留意见，检查后随下一条问题发送。`/changes clear` 可清空意见。
4. 输入 `/timeline` 按轮次查看问答与文件变更。最新一轮关联的检查点可以确认撤销并回退对话。Shell 命令的副作用需要单独处理。
5. 使用 `/sessions rename 登录流程` 修改会话标题，下次用 `/resume` 按标题查找。`Ctrl+R` 搜索输入历史，`Ctrl+G` 或 `/edit` 调用 `$VISUAL` / `$EDITOR` 编辑草稿，`/paste` 或 `/attach clipboard` 粘贴剪贴板图片，`--no-history` 关闭输入历史、最近模型和推理强度偏好的磁盘读写。
6. 在 `.mint/agents/`、`.agents/agents/`、`.claude/agents/` 或 `$MINT_HOME/agents/` 放置自定义代理 Markdown 配置后，可通过 `mint --agent NAME`、`/agent use NAME` 或 `delegate_task` 使用；在对应 `commands/*.md` 目录放置自定义斜杠命令后，可通过 `/commands` 查看并直接输入 `/<name> [参数]` 展开执行；输入 `/init` 可分析仓库结构并生成或更新 `AGENTS.md`；交互式 TTY 会话中模型还可调用 `ask_user` 发起结构化澄清提问，并支持弹性文件编辑匹配、复合 Shell 权限规则、`lsp_implementation`/`lsp_incoming_calls`/`lsp_outgoing_calls` 与按需 MCP 资源工具。`--hook stop=CMD` 与其他钩子支持结构化 JSON 决策（`decision`、`reason`、`system_message`）；`--serve` 同时兼容扁平 JSONL v1 与 JSON-RPC 2.0 信封（新增 `agents/list` 方法）。

Windows 原生控制台和 WSL2 都支持全屏显示和执行中输入。窗口至少需要 42 列、14 行，并且支持彩色 VT 输出。用 `mint --doctor` 查看当前终端能力。查看帮助、历史、工具和差异时，按 `/` 查找，回车后用 `n` 或 `N` 跳转，按 `Esc` 退出。

自动保存会把对话和文件快照以明文写入本地，敏感项目可以去掉 `--auto-session`。

> 详细参数、费用预算、沙箱隔离及数据外发范围见 [CLI 用法](docs/cli.md) 与 [工作区权限](docs/workspace.md)。

## 文档

- [CLI 用法](docs/cli.md)：命令参数、配置文件、快捷键、JSON 输出与数据外发说明
- [服务与模型](docs/providers.md)：OpenAI、Anthropic、Gemini、本地模型与连通性诊断
- [工作区与权限](docs/workspace.md)：文件编辑、Shell、沙箱、自动验证、MCP/LSP 与 Hooks
- [会话与撤销](docs/sessions.md)：命名会话、中断续跑与选择性撤销
- [上下文与预算](docs/context.md)：`AGENTS.md`、上下文压缩与单问/进程费用上限
- [构建、嵌入与测试](docs/development.md)：多平台预设、C++ 嵌入方式与测试说明
- [架构与运行时](docs/architecture.md) · [运行时 API](docs/runtime.md) · [与其他 CLI 对比](docs/cli-comparison.md)
