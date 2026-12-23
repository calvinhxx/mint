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

### 2. 运行

在目标项目根目录设置 API 密钥并启动：

```sh
export OPENAI_API_KEY="your-key"
mint                             # 进入交互模式
mint "这个项目从哪里启动？"      # 单次提问
```

如果启动 Mint 的终端同时设置了 `OPENAI_API_KEY` 和 `GEMINI_API_KEY`，输入 `/providers` 检查识别结果，`/model` 依次选择服务商、模型和该模型可用的推理强度。按 Esc 取消会保留原来的模型和对话。`/model google:` 直接浏览 Gemini。切换服务商会开启空白对话，想保留原来的内容请先 `/save work`。更多选项见 [服务与模型配置](docs/providers.md)。

输入 `/reasoning` 可以单独调整强度，`/reasoning show` 查看当前值。也可以直接输入 `/reasoning high` 或 `/reasoning default` 恢复模型默认值。Mint 按服务商和模型分别记住选择。无法确认可用档位时会跳过自动选档，仍可用 `/reasoning` 查看手动选项。参见[推理强度与兼容性](docs/providers.md#reasoning-effort)。

在 macOS 上也可以输入 `/connect google keychain`，等隐藏输入框出现后再输入密钥。只支持官方端点。凭据保存在系统钥匙串，重启 Mint 后生效。`/models favorite` 收藏当前模型，`/models default` 将它设为启动默认值。命令行参数和环境变量优先。

## 常用能力

Mint 默认只读。写文件和执行命令需要在启动时显式开启。默认逐次询问，也可以设置临时授权。用 `/permissions` 检查当前权限，`/permissions reset` 清除临时授权。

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

### 试一次从提问到审阅的流程

在项目根目录执行 `mint --tui --edit --auto-session`，按下面的顺序试用。

1. 用 `/preview 解释 @README.md` 检查引用的文件内容、当前模型和排队附件。这一步只读本地数据。确认后再输入实际问题。
2. 执行中用 `/steer 优先检查测试` 调整当前任务，用 `/queue 还需要哪些测试` 排下一轮。可用 `/pause`、`/go`、`/cancel` 控制进度。
3. 输入 `/view tools` 展开上轮调用，`/changes all` 查看各检查点的文件差异。用 `/changes comment` 给文件或变更块留意见，检查后随下一条问题发送。`/changes clear` 可清空意见。
4. 输入 `/timeline` 按轮次查看问答与文件变更。最新一轮关联的检查点可以确认撤销并回退对话。Shell 命令的副作用需要单独处理。
5. 使用 `/sessions rename 登录流程` 修改会话标题，下次用 `/resume` 按标题查找。`Ctrl+R` 搜索输入历史，`--no-history` 关闭输入历史、最近模型和推理强度偏好的磁盘读写。

全屏显示和执行中输入需要支持的 POSIX 终端。自动保存会把对话和文件快照以明文写入本地，敏感项目可以去掉 `--auto-session`。

> 详细参数、费用预算、沙箱隔离及数据外发范围见 [CLI 用法](docs/cli.md) 与 [工作区权限](docs/workspace.md)。

## 文档

- [CLI 用法](docs/cli.md)：命令参数、配置文件、快捷键、JSON 输出与数据外发说明
- [服务与模型](docs/providers.md)：OpenAI、Anthropic、Gemini、本地模型与连通性诊断
- [工作区与权限](docs/workspace.md)：文件编辑、Shell、沙箱、自动验证、MCP/LSP 与 Hooks
- [会话与撤销](docs/sessions.md)：命名会话、中断续跑与选择性撤销
- [上下文与预算](docs/context.md)：`AGENTS.md`、上下文压缩与单问/进程费用上限
- [构建、嵌入与测试](docs/development.md)：多平台预设、C++ 嵌入方式与测试说明
- [架构与运行时](docs/architecture.md) · [运行时 API](docs/runtime.md) · [与其他 CLI 对比](docs/cli-comparison.md)
