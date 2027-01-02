# Soloua

一个 C99 编写的极简 coding agent：readline REPL、OpenAI-compatible chat provider、内置工具，以及一个 LuaJIT codemode 沙盒。在 codemode 中，模型编写一小段 Lua 脚本，在沙盒内组合工具调用并筛选大输出；只有脚本输出会进入对话上下文。

[English README](README.md)

## 文档

| 文档 | 内容 |
| --- | --- |
| [`docs/config.md`](docs/config.md) | 配置文件、环境变量、优先级与自省命令 |
| [`docs/instructions.md`](docs/instructions.md) | AGENTS.md / CLAUDE.md 指令与自定义斜杠命令 |
| [`docs/skills.md`](docs/skills.md) | Agent Skills 的发现与调用 |
| [`docs/mcp.md`](docs/mcp.md) | MCP stdio / Streamable HTTP servers 与项目级配置 |
| [`docs/plugins.md`](docs/plugins.md) | 共享库 hook 插件与 C ABI |
| [`docs/codemode.md`](docs/codemode.md) | LuaJIT codemode、自定义工具、限制与沙盒约定 |
| [`docs/subagent.md`](docs/subagent.md) | `subagent` 委派：独立上下文、可恢复会话、后台任务、模型与工具范围 |
| [`docs/library.md`](docs/library.md) | `libsoloua` 共享/静态引擎库：API、事件、操作与链接方式 |
| [`docs/web.md`](docs/web.md) | `soloua-web` 浏览器前端：pane、会话、worker 协议与 HTTP API |

## 特性

- 单个 C99 二进制，链接 `libcurl`、`json-c`、`readline`、`LuaJIT`；无框架、无运行时依赖管理、无守护进程。
- 引擎同时构建为库（`libsoloua.so` 与 `libsoloua.a`，公开头文件 `libsoloua.h`）；REPL 与浏览器前端（`soloua-web`）都是动态链接它、仅使用公开接口的薄前端（见 [`docs/library.md`](docs/library.md)）。
- `soloua-web`：本地浏览器界面，含工作区目录选择、会话选择、流式聊天（文本、推理与工具卡片）、可选的简约模式（把工具卡片与推理折叠成紧凑摘要行）、输入框图片附件，并可像 tmux 窗口一样并行打开多个 pane（同一工作区也可多个）（见 [`docs/web.md`](docs/web.md)）。
- readline REPL，支持持久化历史、斜杠命令与 Tab 补全；`-p/--prompt` 执行单个任务后退出。
- OpenAI-compatible chat-completions provider，默认使用 SSE 流式响应（也接受普通 JSON 响应）；每个工作目录对应一个会话。
- 内置工具：`read`、`write`、`edit`、`find`、`grep`、`ls`、`bash`；`read` 同时支持图片（按内容识别 JPEG、非动图 PNG、GIF、WebP、BMP）。
- Agent Skills（`SKILL.md`）、MCP servers（stdio 与 Streamable HTTP），以及本地 C ABI hook 插件（`user_prompt`、`pre_tool`、`post_tool`、`turn_end`）。
- `define_tool` 自定义 LuaJIT 工具，持久化到项目或全局 `tools.json`。
- 确定性的上下文压缩（不调用模型）；完整历史被保留，`recall` 可取回被压缩的消息和工具输出。
- `subagent` 委派：fork 出的独立 agent turn，拥有自己的上下文、可恢复的 pinned 会话、可等待/取消/跟进的后台任务、模型覆盖与每次调用的工具白名单（见 [`docs/subagent.md`](docs/subagent.md)）。

## 构建

依赖：C99 编译器（GCC / Clang）、GNU make、`pkg-config`、libcurl >= 7.16.2 / json-c >= 0.13 / readline / LuaJIT >= 2.1 的开发头文件。Git 源代码检出还需要 `autoconf`（含 `autoheader`）生成 `./configure` 与 `config.h.in`；发布 tarball 已自带两者。

```sh
# Debian / Ubuntu
sudo apt install build-essential pkg-config autoconf libcurl4-openssl-dev libjson-c-dev libreadline-dev libluajit-5.1-dev
# Alpine:  sudo apk add build-base pkgconf autoconf curl-dev json-c-dev readline-dev luajit-dev
# Void:    sudo xbps-install -S gcc make pkg-config autoconf curl-devel json-c-devel readline-devel luajit-devel
# macOS (Homebrew): brew install libcurl json-c readline luajit autoconf

./autogen.sh        # 仅 Git 检出需要：由 configure.ac 生成 ./configure 与 config.h.in
./configure         # 探测目标平台/编译器/依赖并生成 Makefile 与 config.h
make                # 生成 libsoloua.so / .dylib、libsoloua.a、./soloua 与 ./soloua-web
make test           # 离线端到端测试，不需要网络或 API key
make sanitize       # ASan + UBSan 构建并运行全量测试
make coverage       # gcov 行/分支覆盖率报告与回归阈值
make valgrind       # 生成 ./soloua-debug 并并行运行 Valgrind 冒烟测试
make valgrind-full  # 更完整的 Valgrind 测试（含 fd 泄漏检查）
make install        # 安装到 --prefix/--bindir/--libdir/--includedir 指定的目录
make dist           # 生成发布 tarball（需要 git 检出），自带 ./configure 与 config.h.in
make distcheck      # 解包、构建并测试发布 tarball
make clean          # 清理构建产物；make distclean 同时删除 Makefile/config.h/config.status
```

`./configure` 始终使用 `-std=c99 -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wundef -Wshadow`；`CFLAGS` 默认为 `-O2`，只放优化调优（`./configure CFLAGS="-O0 -g"` 不会丢掉警告与 C99 模式）。默认产物可移植；若想针对构建机 CPU 优化，加 `--enable-native` 启用 `-march=native`。安装路径由 `./configure --prefix=... --bindir=... --libdir=... --includedir=...` 决定（也可 `make install BINDIR=... LIBDIR=... INCDIR=... DESTDIR=...`）。交叉编译时传 `CC=<交叉编译器>`；用于库名与链接参数的目标系统取自 `${CC} -dumpmachine`。

用 `make clean && make CC=clang test` 检查 Clang 构建。`make sanitize` 关闭 LeakSanitizer（它依赖 `ptrace`，在受限容器中会失败）；泄漏检查由 `make valgrind` / `make valgrind-full` 负责。`make valgrind-full` 会跳过依赖墙钟超时的测试，它们在 Valgrind 下过于紧张。

## 快速开始

```sh
mkdir -p ~/.config/soloua
cp config.example ~/.config/soloua/config   # 设置 endpoint、api_key、model
./soloua
```

在 agent 工作的目录中启动 Soloua。endpoint、key 与 model 也可通过 `SOLOUA_ENDPOINT`、`SOLOUA_API_KEY`、`SOLOUA_MODEL` 提供。配置是自描述的：

```sh
soloua -C path     # 查找顺序与加载状态
soloua -C schema   # 每个 key 的类型、默认值与环境变量
soloua -C show     # 生效值及其来源（不打印 API key）
soloua -C init     # 带注释的模板（与 config.example 相同）
```

无需进入 REPL 即可执行单个任务；答案与进度输出到 stdout，banner 输出到 stderr：

```sh
soloua -p "list every TODO and fix the easy ones" | tee report.txt
soloua -p '!make test'   # 直接运行 shell 命令；退出码为该命令的退出码
soloua -r -p "continue"  # 先恢复当前 .soloua_sess.json
```

也可以使用浏览器界面：`./soloua-web --root ~/Projects` 会打印
`http://127.0.0.1:8787/` 链接和访问令牌；打开链接后在密码框中输入令牌，再选择工作区、恢复已有会话或开始
新会话。每个打开的工作区都是一个 pane，可并行工作。要在别处访问它，让它继续监听回环地址，
并在前面放一个带认证的反向代理，用 `--public-url https://agent.example` 声明该代理地址；
详见 [`docs/web.md`](docs/web.md)。`soloua-web` 接受会话深链
（`/?workspace=...&session=...`）以聚焦或打开指定会话；可选的
[`examples/raemote-notify/`](examples/raemote-notify/) 插件会在每轮结束时发送
Raemote 通知，点击通知会在 Raemote app 中打开该链接。

非交互退出码：`0` 成功，`1` 请求或模型失败，`130` Ctrl-C；`!cmd` 返回命令自身的退出码。其他 CLI 选项：`-c/--config <file>` 指定配置文件，`-C/--config-info <path|schema|show|init>` 探查配置，`-h/--help` 打印用法与命令列表，`-V/--version` 打印版本。位置参数与未知选项均视为错误。

## 配置

配置从按行排列的 `key = value` 文件读取，路径依次为 `-c/--config` 指定的文件、`$SOLOUA_CONFIG`、`$XDG_CONFIG_HOME/soloua/config`、`~/.config/soloua/config`。环境变量覆盖配置文件。配置文件所在目录称为 config dir，同时存放 `AGENTS.md`、`skills/`、`commands/`、`mcp.json`、`plugins/`、`tools.json` 与 `history`。可复制的模板为 [`config.example`](config.example)，由 `soloua -C init` 生成。

| Key | 环境变量 | 默认值 |
| --- | --- | --- |
| `endpoint` | `SOLOUA_ENDPOINT` | `https://example.com`（占位值） |
| `api_key` | `SOLOUA_API_KEY` | 未设置 |
| `model` | `SOLOUA_MODEL` | `model-id`（占位值） |
| `reasoning_effort` | `SOLOUA_REASON` | `high` |
| `temperature` | `SOLOUA_TEMP` | `0.7` |
| `timeout` | `SOLOUA_TIMEOUT` | `120` |
| `system_prompt` | `SOLOUA_SYSPROMPT` | 内置 |
| `tmpdir` | `SOLOUA_TMPDIR` | `$TMPDIR/soloua` 或 `/tmp/soloua` |
| `user_agent` | `SOLOUA_USER_AGENT` | `soloua/0.1.1` |
| `session_header` | `SOLOUA_SESSION_HEADER` | `x-opencode-session` |
| `context_window` | `SOLOUA_CONTEXT_WINDOW` | `auto`（读取 `/models`，回退 `128000`） |
| `reserve_tokens` | `SOLOUA_RESERVE_TOKENS` | `16384` |
| `cut_at` | `SOLOUA_CUT_AT` | `0.9` |
| `shell` | `SOLOUA_SHELL` | 自动检测 |
| `no_color` | `NO_COLOR` | `false` |
| `reasoning_color` | `SOLOUA_REASONING_COLOR` | `2` |
| `tool_color` | `SOLOUA_TOOL_COLOR` | `4` |
| `verbose` | `SOLOUA_VERBOSE` | `false` |
| `stream` | `SOLOUA_STREAM` | `true` |

其他变量：`SOLOUA_CONFIG`（配置文件路径）、`SOLOUA_MCP_CONFIG`（最后加载的额外 MCP 配置）、`TMPDIR` 与 `SHELL`（回退）。完整语义、优先级及与会话文件的交互见 [`docs/config.md`](docs/config.md)；解析逻辑与 schema 表位于 [`config.c`](config.c)。

会话 ID（UUID）保存在 `.soloua_sess.json` 中，并作为 `session_header` 请求头发送；它不会出现在请求体中。配置文件修改在重启后生效；`/model` 等 REPL 命令立即生效。

## REPL 命令

| 命令 | 用途 |
| --- | --- |
| `/help`、`/quit` | 用法与命令列表；退出 |
| `/clear`、`/new [name]`、`/resume [id\|name]`、`/fork [name]` | 重置对话或管理会话 |
| `/export [path]`、`/name [name]`、`/usage` | 导出（HTML/MD/JSON）、命名与 token 用量 |
| `/model [id]`、`/reasoning [level]`、`/temperature [v]` | 查看或修改模型参数 |
| `/verbose [on\|off]` | 切换详细/简约输出 |
| `/stream [on\|off]` | 切换 SSE 流式响应或单次 JSON 响应 |
| `/endpoint [url]`、`/api_key [key]` | 查看或修改 provider endpoint 与 key（不回显） |
| `/compact`、`/context` | 确定性压缩与上下文预算状态 |
| `/skills`、`/mcp`、`/plugins [disable\|enable <name>]` | 列出已发现的技能、MCP servers 与 hook 插件；在运行时启用/禁用插件 |
| `/refresh [tools\|mcp\|skills\|plugins]` | 无需重启即可重新加载运行时注册表 |
| `/models`、`/config [path\|schema\|show\|init]` | 列出 endpoint 模型；配置自省 |
| `!command` | 绕过模型执行本地 shell 命令 |

响应默认通过 SSE 流式返回（`stream = true`，并请求 `stream_options.include_usage`）；内容与 reasoning 随 token 到达即时打印，tool_call 参数分片会被重新拼接，provider 若返回普通 JSON 也能透明处理。`/stream off`、`stream = false` 或 `SOLOUA_STREAM=0` 改为单次 JSON 响应。verbose 模式（`/verbose on`、`verbose = true` 或 `SOLOUA_VERBOSE=1`）会完整打印 reasoning 与详细的 tool_call 预览。简约模式（默认；`/verbose off`、`verbose = false` 或 `SOLOUA_VERBOSE=0`）不再打印详细预览，而是用两行随流式输出原地刷新的状态行：`--- tool use(3): bash, read, edit...` 与 `--- Reasoning(5k): ...tail...`（reasoning 按字符数统计）。tool use 使用蓝色（ANSI 256 色索引 4），reasoning 使用绿色（索引 2），可通过 `tool_color` 与 `reasoning_color` 自定义，`no_color` 会禁用全部 ANSI 样式。每行按检测到的终端宽度截断（宽度未知时按 120 列），因此不会折行；工具名保留前面的条目，reasoning 显示最新文本，截断时以 `...` 结尾。计数会跨连续的 reasoning 与工具调用轮次累加，在出现给用户看的内容或工具错误时固定到输出上方并清空重置。行尾反斜杠可将输入续至下一行。Tab 补全覆盖命令、内置命令参数、模型 ID 与归档会话 ID。前导空格跳过 readline 历史。接受的 REPL 输入会保存到 config dir 的 `history`（权限 0600，最多保留 1000 条），下次启动自动加载。Ctrl-C 不会终止 agent：它会终止正在运行命令的进程组、放弃等待中的 API 请求，或清空当前输入行。

## Skills

`SKILL.md` 格式的 Agent Skills 在启动时及 `/refresh skills` 时被发现，查找位置为 config dir 的 `skills/<name>/SKILL.md`、git root 与 cwd 的 `.agents/skills/` 和 `.soloua/skills/`。仅名称、描述与路径被注入 system prompt；正文由模型在需要时读取。`/skills` 列出技能，`/<skill-name> [arguments]` 调用技能。实现位于 [`skills.c`](skills.c) 与 [`session.c`](session.c)（技能发现与 prompt 注入）；细节见 [`docs/skills.md`](docs/skills.md)。

## MCP

极简 MCP 客户端支持 stdio 与 Streamable HTTP，使用标准 `mcpServers` JSON 格式配置。配置依次从 config dir 的 `mcp.json`、git root 与 cwd 的 `.mcp.json` / `.soloua/mcp.json`，以及 `SOLOUA_MCP_CONFIG` 指定的文件加载；后加载的定义覆盖同名 server。

```json
{
  "mcpServers": {
    "files": {
      "command": "npx",
      "args": ["-y", "@modelcontextprotocol/server-filesystem", "/path/to/notes"],
      "env": {"SOME_VAR": "value"}
    },
    "gateway": {
      "url": "http://127.0.0.1:8080/mcp",
      "headers": {"Authorization": "Bearer token"}
    }
  }
}
```

Servers 在启动时及 `/refresh mcp` 时连接；每个工具以 `mcp__<server>__<tool>` 暴露给模型，并以 `tools.mcp__<server>__<tool>` 暴露给 codemode。`/mcp` 列出 servers 与工具。Resources、prompts 与服务端发起的请求尚未实现。实现位于 [`mcp.c`](mcp.c)；细节见 [`docs/mcp.md`](docs/mcp.md)。

## Plugins

Hook 插件为本地共享库，从 config dir 的 `plugins/`、git root 的 `.soloua/plugins/` 与 cwd 的 `.soloua/plugins/` 加载；后加载的目录覆盖同名插件。[`soloua_plugin.h`](soloua_plugin.h) 中的固定 C ABI 定义四个 hook：`user_prompt`、`pre_tool`、`post_tool`、`turn_end`。每个 hook 在隔离的 worker 进程中运行并有硬超时；插件可通过 `soloua_api` vtable 同步调用 Soloua 工具，且不会再次触发 hook。失败默认被报告并忽略；当插件声明 `SOLOUA_PLUGIN_FAIL_CLOSED` 时，`pre_tool` 失败会拒绝该次调用。`/plugins` 列出已加载插件、hook、路径与加载错误；`/plugins disable <name>` 与 `/plugins enable <name>` 在运行时启用/禁用插件，`/refresh plugins` 重新扫描并探测插件文件（替换 `.so` 后下一次 hook 调用即生效）。

```sh
# 构建并安装 turn-end 通知示例
cc -shared -fPIC -I. $(pkg-config --cflags json-c) \
   -o bark-notify.so examples/bark-notify/bark-notify.c \
   $(pkg-config --libs json-c) -lcurl
cc -shared -fPIC -I. $(pkg-config --cflags json-c) \
   -o raemote-notify.so examples/raemote-notify/raemote-notify.c \
   $(pkg-config --libs json-c) -lcurl
mkdir -p ~/.config/soloua/plugins
cp bark-notify.so raemote-notify.so ~/.config/soloua/plugins/
```

实现位于 [`plugin.c`](plugin.c) 与 [`soloua_plugin.h`](soloua_plugin.h)；ABI、事件 schema 与失败规则见 [`docs/plugins.md`](docs/plugins.md)；示例见 [`examples/bark-notify/`](examples/bark-notify/) 与 [`examples/raemote-notify/`](examples/raemote-notify/)。

## 工具与 Codemode

模型可直接调用十个内置工具（`read`、`write`、`edit`、`find`、`grep`、`ls`、`bash`、`define_tool`、`codemode`、`subagent`）以及自定义工具与 MCP 工具；上下文 cut 之后 `recall` 可用。Codemode 脚本可调用除 `codemode` 和 `subagent` 之外的所有工具。工具定义与执行位于 [`tools.c`](tools.c)。读取文件、命令输出与 provider 响应都有大小上限（只读普通文件、命令输出 8 MiB、单次 provider 响应 64 MiB），失控的来源会直接失败而不是耗尽内存。

`subagent` 在独立上下文与 pinned 会话中运行一次 fork 出的 agent turn。阻塞模式把进度作为嵌套事件（带 `"sub"` 字段）流回并返回最终回复与 `session: <id>`；`background: true` 立即返回句柄，由 `wait`/`list`/`cancel` 管理运行中的任务（超时与 Ctrl-C 不会杀掉它们），每个子进程拥有私有 MCP server，因此并发 subagent 互不干扰。把该 id 作为 `session` 传回即可在同一子会话中继续迭代；`model` 与 `tools` 用于收窄本次运行（`tools` 仅在本次调用生效，且永远不能授予 `subagent` 自身）。详见 [`docs/subagent.md`](docs/subagent.md)；实现位于 [`subagent.c`](subagent.c)。

```lua
-- codemode：在沙盒内筛选；只有返回值进入模型上下文
local txt = tools.read({path = "src/main.c"})
local lines = {}
for line in txt:gmatch("[^\n]+") do
  if line:find("TODO") then lines[#lines + 1] = line end
end
return {count = #lines, lines = lines}
```

`codemode` 接受原始 Lua 5.1（LuaJIT）源码，在 fork 出的 worker 中执行（JIT 保持开启），具有 256MB 内存限制、输出截断、可选的首行 `-- @options: {"max_output_tokens": 10000, "timeout_ms": 60000}`，以及仅在成功时提交的 store 写入。全局对象包括 `tools.*`、`text()`、`return`、`print`/`console.*`、`exit()`、`store()`/`load()`、`api()`、`ALL_TOOLS`、`searchTools()`、`describeTool()` 与 `describeNamespace()`。完整约定见 [`docs/codemode.md`](docs/codemode.md)；沙盒与工具桥位于 [`codemode.c`](codemode.c)。

`define_tool` 将自定义 LuaJIT 工具保存到 git root 的 `.soloua/tools.json`（`scope: "project"`，默认）或 config dir 的 `tools.json`（`scope: "global"`）。各层按 config dir < git root < cwd 合并；定义不会发送给 provider，也不会保存在会话文件中。注册表与合并逻辑位于 [`tools.c`](tools.c)；脚本运行时位于 [`codemode.c`](codemode.c)；详见 [`docs/codemode.md`](docs/codemode.md#custom-tools)。

## 会话

工作目录中的 `.soloua_sess.json` 保存当前会话：会话 ID、名称、模型参数、完整消息历史、token 用量、压缩状态、codemode store 与工具 schema。每个会话同时镜像到 `.soloua_sessions/<session_id>.json`，供 `/resume` 与 `/fork` 使用。启动时总是开始新会话；`-r/--resume` 或 `/resume` 才会显式恢复旧会话，并打印最后一条用户提示与助手回复。这些文件包含完整对话，可能含有密钥：它们以仅本人可读写的权限创建（文件 0600，`.soloua_sessions` 目录 0700）并被 `.gitignore` 排除；不应提交，也不应在同一目录并发运行两个 Soloua CLI 引擎。

## 测试与故障排查

`make test` 针对本地 mock OpenAI endpoint 运行 `tests/soloua_tests.py`，覆盖 provider schema、REPL 命令、会话、工具、自定义工具、codemode、subagent、压缩与 recall、Skills、插件与 MCP。不需要网络或 API key。`make coverage` 会通过 gcov 转储纳入 fork 子进程，并强制总行覆盖率不低于 90%、分支覆盖率不低于 64%。

| 现象 | 原因 / 处理 |
| --- | --- |
| 缺少头文件或 `pkg-config` 找不到包 | 安装 libcurl / json-c / readline / LuaJIT 开发包 |
| `Illegal instruction` | 用 `--enable-native`（或 `-march=native`）为另一台 CPU 构建；去掉该选项重新 `./configure` 并 `make` |
| 请求失败 | 查看打印的 `--- provider error: <METHOD> <URL> -> ...` 行；核对 endpoint（包括 `/v1` 之类前缀）、API key 与 model，或使用 `/models` |
| bash 反复超时 | 提高 `SOLOUA_TIMEOUT`，或用 `nohup ... &` 在后台运行长任务 |
| codemode 超时或内存错误 | 通过 `-- @options` 调整 `timeout_ms` / `max_output_tokens`，或在脚本内聚合结果；单个脚本的硬限制为 256MB |
| 会话状态过期 | 状态保存在 `.soloua_sess.json`；使用 `/clear`、`/new` 或 `/resume` |

## 致谢

- [Solo-C](https://github.com/luxferre/solo-c)（Luxferre，public domain）：单文件 coding agent 的设计来源，包括 readline REPL、fork+curl provider shim、会话与 Ctrl-C 处理。
- [pi](https://github.com/earendil-works/pi)（earendil-works）：codemode 工具桥、options 行、输出格式、发现 API、store 与限制设计。
- [LuaJIT](https://luajit.org/)（Mike Pall）：嵌入式 Lua 运行时。

## 许可证

Soloua 以 GNU Lesser General Public License v3.0 或更高版本（LGPL-3.0-or-later）授权。LGPLv3 条款见 [`LICENSE`](LICENSE)，其补充的 GNU GPLv3 条款见 [`COPYING`](COPYING)。前端程序可以按 LGPL 链接 `libsoloua` 而无需自身采用 LGPL；对库本身的修改仍需保持 LGPL。
