# Soloua

[English README](README.md)

## 文档

- [`docs/config.md`](docs/config.md) — 配置文件、环境变量与优先级
- [`docs/instructions.md`](docs/instructions.md) — AGENTS.md / CLAUDE.md 指令与自定义斜杠命令
- [`docs/skills.md`](docs/skills.md) — Agent Skills 发现与调用
- [`docs/mcp.md`](docs/mcp.md) — MCP stdio/HTTP servers 与项目级配置
- [`docs/plugins.md`](docs/plugins.md) — 共享库 hook 插件与 C ABI
- [`docs/codemode.md`](docs/codemode.md) — LuaJIT codemode 参考

一个 C99 编写的极简 coding agent：readline REPL、OpenAI-compatible chat provider、内置工具，以及一个 LuaJIT codemode 沙盒。在 codemode 中，模型写一小段 Lua 脚本，在沙盒里组合工具调用、筛选大输出，只有脚本的结果回到对话上下文。

- 单个 C99 二进制，链接 `libcurl`、`json-c`、`readline`、`LuaJIT`；没有框架、运行时依赖管理或守护进程。
- readline REPL，支持斜杠命令和 Tab 补全；`-p/--prompt` 运行一个任务后退出（非交互）。
- OpenAI-compatible chat-completions provider；会话保存在工作目录的 `.soloua_sess.json`。
- 基础工具：`read`、`write`、`edit`、`find`、`grep`、`ls`、`bash`。`read` 同时支持文本文件和图片附件（按内容识别 JPEG、非动图 PNG、GIF、WebP、BMP）。
- 支持 Agent Skills（`SKILL.md` 自动发现、system prompt 注入名称/描述/路径、`/<skill>` 调用）和基于 stdio 或 Streamable HTTP 的 MCP servers（`mcp.json` 配置，工具以 `mcp__<server>__<tool>` 暴露给模型与 codemode）。
- hook 插件：本地 `.so` 共享库可导出 [`soloua_plugin.h`](soloua_plugin.h) 中的 C ABI，在 `user_prompt`、`pre_tool`、`post_tool`、`turn_end` 时机介入；每个 hook 在隔离 worker 中运行，有硬超时和可选的 fail-closed 拒绝策略。
- `define_tool`：模型可以在会话中定义/更新自己的 LuaJIT 工具；新工具立即出现在工具 schema 和 codemode 的 `tools.*` 中，并持久化到项目的 `.soloua/tools.json`（`scope: "project"`，默认）或配置目录的 `tools.json`（`scope: "global"`，适合 web 搜索这类跨项目能力），让工具集越用越顺手。
- `codemode`：嵌入 LuaJIT 的沙盒，提供 `tools.*`、`text()`、`return`、`print`/`console.*`、`exit()`、`store()`/`load()`、`api()`、`ALL_TOOLS`、`searchTools()`、`describeTool()`、结果截断、超时、内存限制，以及成功才提交的 store。
- `codemode` 在 fork 出的独立 LuaJIT worker 中运行：JIT 保持开启，`timeout_ms` 和 Ctrl-C 由父进程直接 kill worker 实现，不需要指令 hook。
- 确定性的上下文压缩（不调用模型）：完整历史留在会话里，请求时用摘要替换旧消息；摘要保留首/当前用户请求、文件与动作台账、kept read、工作集整文件，cut 之后模型可用 `recall` 取回原始消息和工具输出。

## 构建

依赖：

- C99 编译器（GCC / Clang）、GNU make、`pkg-config`
- 开发头文件：libcurl、json-c、readline、LuaJIT 2.1
  - Debian / Ubuntu:
    `sudo apt install build-essential pkg-config libcurl4-openssl-dev libjson-c-dev libreadline-dev libluajit-5.1-dev`
  - Alpine: `sudo apk add build-base pkgconf curl-dev json-c-dev readline-dev luajit-dev`
  - Void: `sudo xbps-install -S gcc make pkg-config curl-devel json-c-devel readline-devel luajit-devel`

```sh
make                # 生成 ./soloua
make test           # 离线端到端测试，不需要网络或 API key
make valgrind       # 生成 ./soloua-debug 并并行运行 Valgrind 冒烟测试
make install        # 默认 $(PREFIX)/bin/soloua
make install DIR=$HOME/.local/bin
make clean
```

默认编译参数为 `-Wall -Wextra -O2 -std=c99 -march=native`。在不支持 `-march=native` 的机器上：

```sh
make CFLAGS="-Wall -Wextra -O2 -std=c99"
```

## 运行

```sh
# 推荐：复制示例配置并填入自己的 endpoint / api_key（见 config.example）
mkdir -p ~/.config/soloua
cp config.example ~/.config/soloua/config
./soloua

# 也可以用环境变量临时覆盖：
# export SOLOUA_ENDPOINT=https://your-endpoint/v1
# export SOLOUA_API_KEY=your-key-here
```

在你想让 agent 工作的目录启动。每次启动都会开始新 session，不会自动 resume 旧会话。当前会话保存在该目录的 `.soloua_sess.json`，旧会话归档在 `.soloua_sessions/<session_id>.json`；需要恢复时请显式使用 `/resume`（或 `soloua -r` 恢复当前 `.soloua_sess.json`）。

也可以用 `-p/--prompt` 传一个任务，跑完一轮就退出（stdout 输出答案和进度，stderr 输出 banner，适合管道/脚本）：

```sh
soloua -p "列出所有 TODO，并修复简单的那些" | tee report.txt
soloua -p '!make test'   # 直接执行 shell，退出码就是命令退出码
```

非交互模式退出码：`0` 成功，`1` 请求/模型失败，`130` Ctrl-C，`!cmd` 返回命令自己的退出码。

命令行选项使用标准开关，位置参数和未知选项都是错误。`-p` / `--prompt <text>` 运行一个任务后退出；`-r` / `--resume` 先恢复当前 `.soloua_sess.json`；`-c` / `--config <path|schema|show|init>` 执行配置命令；`-h` / `--help` 打印用法和 REPL 命令列表；`-V` / `--version` 打印版本。配置本身是自描述的：`soloua -c path` 显示读取顺序和加载状态，`soloua -c schema` 列出所有键、类型、默认值和环境变量，`soloua -c show` 显示当前生效值及来源（不显示 API key），`soloua -c init` 打印带注释的配置模板。

### 环境变量

| 变量 | 含义 | 默认值 |
| --- | --- | --- |
| `SOLOUA_API_KEY` | `Authorization: Bearer ...` | 未设置 |
| `SOLOUA_ENDPOINT` | OpenAI-compatible API base URL（默认占位地址，需自行配置） | `https://example.com` |
| `SOLOUA_MODEL` | 模型 ID（默认占位值，需自行配置） | `model-id` |
| `SOLOUA_REASON` | `reasoning_effort` | `high` |
| `SOLOUA_TEMP` | 采样温度 | `0.7` |
| `SOLOUA_TIMEOUT` | 单条 shell 命令默认超时（秒）；`<=0` 不限制 | `120` |
| `SOLOUA_SYSPROMPT` | 完全替换内置 system prompt | 内置 |
| `SOLOUA_TMPDIR` | 临时文件目录（bash 截断输出、codemode 完整输出） | `$TMPDIR/soloua` 或 `/tmp/soloua` |
| `NO_COLOR` | 任意值关闭 ANSI 颜色 | 未设置 |
| `SOLOUA_SHELL` | bash 工具使用的 shell（覆盖配置文件 `shell`） | 配置文件/自动 |
| `SHELL` | 未配置 `shell` 且系统没有 `/bin/bash` 时的回退 | `/bin/bash` |
| `SOLOUA_CONFIG` | 配置文件路径；未设置时读 `$XDG_CONFIG_HOME/soloua/config` 或 `~/.config/soloua/config` | 未设置 |
| `SOLOUA_MCP_CONFIG` | 额外的 MCP `mcpServers` JSON 配置文件（最后加载，可覆盖其他配置） | 未设置 |
| `SOLOUA_CONTEXT_WINDOW` | 模型上下文窗口（tokens，或 `64k` 形式；`auto` 从 `/models` 获取，失败回退 128000） | 配置文件/auto |
| `SOLOUA_RESERVE_TOKENS` | 为回复预留的 tokens | `16384` |
| `SOLOUA_CUT_AT` | 压缩触发比例（0 < cut_at <= 1） | `1.0` |
| `SOLOUA_USER_AGENT` | 请求的 `User-Agent`，用于自报客户端身份 | `soloua/0.1.1` |
| `SOLOUA_SESSION_HEADER` | 承载稳定会话 ID 的请求头名；设为空字符串禁用 | `x-opencode-session` |

所有常规设置都可以写在配置文件里（默认 `~/.config/soloua/config`，或由 `SOLOUA_CONFIG` 指定），包括 `endpoint`、`api_key`、`model`、`reasoning_effort`、`temperature`、`timeout`、`system_prompt`、`tmpdir`、`user_agent`、`session_header`、`context_window`、`reserve_tokens`、`cut_at`、`shell`、`no_color`。可复制模板 [`config.example`](config.example) 由 `soloua -c init` 生成；运行 `soloua -c schema` / `soloua -c show`（或 REPL 中的 `/config`）即可查看编译后的程序自己的 schema 和当前生效值。同名环境变量（以及 `NO_COLOR` / `SHELL` / `TMPDIR`）用于覆盖配置文件。完整参考见 [`docs/config.md`](docs/config.md)。

启动时通过配置文件或环境变量显式设置的 `model` / `temperature` / `reasoning_effort` 会覆盖会话文件里的对应值；否则会话文件里的设置优先。`/endpoint`、`/api_key` 只改当前进程。

每个会话在 `.soloua_sess.json` 中保存一个稳定的 `session_id`（UUID），请求时通过 `x-opencode-session` 头发送（同时作用于 `/chat/completions` 和 `/models` 等 provider 请求）；它不会出现在请求体里。显式恢复同一会话时 ID 不变；普通启动总会生成新的 ID；`/clear` 开始新对话时轮换新 ID。请求 `User-Agent` 默认为 `soloua/0.1.1`（不是 libcurl 默认值），两者都可在配置文件或环境变量中设置。

### REPL 与命令

```text
> /help
> /quit
> /clear                 # 清空对话、codemode store 和压缩状态，保留 system prompt 和自定义工具
> /new [name]            # 开始新 session（可带显示名称），旧 session 保留在 .soloua_sessions/
> /resume [id|name]      # 列出或用 id / 名称恢复 session
> /fork [name]           # 复制当前 session 继续（旧 session 保持不变）
> /export [path]         # 导出 session：默认 HTML，按扩展名支持 .md / .json
> /usage                 # 显示当前 session 累计 token 用量
> /skills                # 列出已发现的 Agent Skills
> /mcp                   # 列出 MCP servers 和工具
> /plugins               # 列出 hook 插件与加载错误
> /refresh [tools|mcp|skills]  # 重新加载运行时注册表（默认全部）
> /compact               # 立即确定性压缩旧对话（不调用模型）
> /context               # 显示 context_window、预算、当前估算和压缩状态
> /models                # 列出 endpoint 的模型
> /model [id]            # 查看或切换模型（同一会话内自由切换）
> /reasoning [level]     # 查看或设置 reasoning_effort（如 minimal/low/medium/high）
> /api_key your-key      # 设置/查看 key（不回显明文）
> /endpoint https://...  # 设置/查看 endpoint
> /temperature 0.3       # 查看或设置采样温度
> /name my-session       # 查看或设置当前 session 的显示名称
> !git status            # 本地 shell，不经过模型
> 长任务可以以反斜杠结尾 \
  接着写下一行
```

行尾反斜杠会把下一行用换行符连接起来。

- `/model [id]` 查看或切换当前会话使用的模型；切换后下一次请求立即生效，自动 context_window 会重新按新模型探测，对话历史保留。REPL 中 `/model <Tab>` 会从启动时缓存的 `/models` 列表补全模型 ID（`/endpoint` 切换后会重新拉取）。
- Tab 补全也覆盖命令参数：`/resume <Tab>` 补全已归档的 session ID，`/refresh`、`/config`、`/reasoning`、`/api_key` 补全各自的固定取值，`/export <Tab>` 保持 readline 的文件名补全；其他内置命令的参数不再退回列出当前目录文件。
- `/reasoning [level]` 查看或设置 `reasoning_effort`（服务端支持的值，如 `minimal`、`low`、`medium`、`high`）；它是 `/reasoning_effort` 的别名。
- `/temperature [value]` 查看或设置采样温度，随请求发送给 endpoint；非数字或非有限值会被拒绝并给出提示。
- `/name [name]` 查看或设置 session 的显示名称，保存在 `.soloua_sess.json` 的 `name` 字段中，不会发送给 endpoint；`/new` 和 `/clear` 会清除旧名称。
- `/new [name]`、`/resume [id|name]`、`/fork [name]` 和 `/export [path]` 管理 session；每个 session 除当前 `.soloua_sess.json` 外还会镜像保存在 `.soloua_sessions/<session_id>.json`。`/resume` 不带参数时按最近修改时间列出所有 session，包含日期时间、session id、显示名称、消息数和首条用户消息的一行摘要（尚未产生 user/assistant 消息的空 session 不会归档也不会列出）；恢复成功后会显示 session id/名称以及最后一轮用户消息和 assistant 回复的最后几行；`/fork` 生成新的 session_id 并沿用当前消息、工具和设置；`/export` 按扩展名写出 `.json`、`.md`，否则写出独立 HTML。
- `/usage` 显示当前 session 累计的 `requests`、`prompt_tokens`、`completion_tokens`、`total_tokens`、`cached_tokens`（保存在会话的 `usage` 字段，不发送给 endpoint；`/new` 和 `/clear` 会重置）。
- `/refresh [tools|mcp|skills]` 无需重启即可重新加载运行时注册表：`tools` 重新读取自定义 `tools.json` 分层，`mcp` 关闭并重连所有已配置的 MCP server（随后重新加载自定义工具以重新计算名称冲突），`skills` 重新扫描 skill 目录。不带参数（或 `all`）三者全部刷新。刷新后的工具和 skill 会更新下一次模型请求的工具 schema 与 system prompt。
- 不支持任意 `/参数` 设置；未知斜杠命令会输出 `unknown command: ...`。
- 启动时会把环境块注入内置 system prompt：`cwd`、`OS`、当前 shell、日期和 git root；并自动读取配置目录的 `AGENTS.md`（默认 `~/.config/soloua/AGENTS.md`）以及 git root 到当前目录各层的 `AGENTS.md`（没有时回退 `CLAUDE.md`）。单文件最多 32KB、总预算 64KB。设置 `system_prompt` / `SOLOUA_SYSPROMPT` 完全替换内置 prompt 时不会注入这些内容。详见 [`docs/instructions.md`](docs/instructions.md)。
- 自定义斜杠命令：在配置目录的 `commands/NAME.md`（默认 `~/.config/soloua/commands/`）和项目 `.soloua/commands/NAME.md`（git root 与当前目录）放入 Markdown 文件即可新增 `/NAME` 命令；文件开头可用 `---` front matter 写 `description: ...`，正文中的 `$ARGUMENTS` 会替换为命令后的参数（没有 `$ARGUMENTS` 时参数追加在正文后）。自定义命令会出现在 `/help` 和 Tab 补全中，不能覆盖内置命令。详见 [`docs/instructions.md`](docs/instructions.md)。
- 配置来自配置文件（经典 Unix 风格的行式 `key = value`，`#` 注释；完整示例见 [`config.example`](config.example)），环境变量优先级高于配置文件；上下文相关键为 `context_window`、`reserve_tokens`、`cut_at`。`context_window` 默认 `auto`：启动后首次需要时从 `/models` 读取当前模型的 `context_length`（也识别 `context_window`、`max_context_length`、`max_model_len`、`context_size` 及 `top_provider.context_length`），取不到则回退 128000。
- 所有 provider 请求（`POST /chat/completions`、`GET /models`，包括 `context_window=auto` 的自动探测）失败时统一输出一行诊断：`--- provider error: <METHOD> <URL> -> HTTP <状态码>: <响应体片段>`；网络错误显示 curl 原因，成功但解析失败显示 `invalid response`。`/models` 失败或返回空列表不再静默。
- REPL 使用 readline，`/` 开头的命令支持 Tab 补全（例如 `/he<Tab>` 补全为 `/help`；多个匹配时列出候选）；其他输入仍按 readline 默认文件名补全处理。
- 行首空格开头的任务不进入 readline 历史，适合临时任务。
- Ctrl-C 不会杀掉 agent：运行命令时杀进程组并报告 130；等 API 时放弃本次请求；输入一半时清空当前行。

## Skills 与 MCP

### Skills

Soloua 支持 Agent Skills 的 `SKILL.md` 格式。启动时以及 `/refresh skills` 时扫描：

- 配置目录的 `skills/<name>/SKILL.md`（默认 `~/.config/soloua/skills/`）
- git root 和当前目录的 `.agents/skills/<name>/SKILL.md` 与 `.soloua/skills/<name>/SKILL.md`

目录名可作为默认 skill 名称；`SKILL.md` 开头可用 `---` front matter 提供 `name:` 和 `description:`。system prompt 只注入每个 skill 的 name、description 和 `SKILL.md` 路径，不会预先读入正文；模型在任务匹配时用 `read` 工具读取。`/skills` 列出所有已发现 skill，`/<skill-name> [arguments]` 会发送一条要求模型使用该 skill 的任务并附上参数。项目目录中的同名 skill 会覆盖用户目录中的定义。完整发现顺序和格式见 [`docs/skills.md`](docs/skills.md)。

### 插件

Soloua 从配置目录 `plugins/`、git root `.soloua/plugins/` 和当前目录 `.soloua/plugins/` 加载本地共享库 hook 插件（同名插件由后扫描的目录覆盖）。插件导出 `soloua_plugin.h` 中的固定 C hook 符号，可介入 `user_prompt`（改写用户输入）、`pre_tool`（拒绝危险工具调用）、`post_tool`（改写/脱敏工具结果）和 `turn_end`（通知与回合摘要）。每个 hook 在独立 worker 进程中执行并有硬超时；hook 可以通过 `soloua_api` vtable 同步调用 Soloua 工具，且 hook 内部发起的工具调用不会再次触发 hook。默认失败只报告并忽略；插件声明 `SOLOUA_PLUGIN_FAIL_CLOSED` 时，`pre_tool` 失败会拒绝工具。`/plugins` 列出已加载插件、hook、路径和加载错误。ABI、事件 schema、失败规则和 macOS 注意事项见 [`docs/plugins.md`](docs/plugins.md)。

### MCP

Soloua 内置 minimal MCP client，支持 stdio 和 Streamable HTTP server。配置文件是标准 `mcpServers` JSON，会按顺序读取配置目录的 `mcp.json`、git root 和当前目录的 `.mcp.json` / `.soloua/mcp.json`，最后读取 `SOLOUA_MCP_CONFIG` 指定的文件（同名 server 由后加载者覆盖）：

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

启动时以及 `/refresh mcp` 时会连接所有配置的 server（spawn stdio 子进程，或向 HTTP URL POST JSON-RPC），完成 `initialize` / `notifications/initialized` 握手并调用 `tools/list`；刷新会先停止已有 server；每个 server 工具的 inputSchema 原样进入模型工具 schema，名称规范化为 `mcp__<server>__<tool>`。模型可以直接调用这些工具，codemode 脚本也可以通过 `tools.mcp__<server>__<tool>(args)` 调用；`/mcp` 列出 server 和工具。server 的 stderr 继承到终端，启动或协议失败会打印诊断但不会阻止 soloua 启动。尚未实现 MCP resources/prompts 和 MCP 内部的 sampling/roots。项目级配置、HTTP session 处理、命名、结果格式和限制见 [`docs/mcp.md`](docs/mcp.md)。

## 工具

模型直接可调用 9 个基础内置工具（外加通过 `define_tool` 定义的任意自定义工具）；发生上下文压缩（cut）后会额外暴露 `recall` 工具。codemode 脚本可调用除 `codemode` 外的所有工具（包括 `define_tool`、自定义工具和 cut 后的 `recall`）：

| 工具 | 参数 | 行为 |
| --- | --- | --- |
| `read` | `path`, `offset?`, `limit?` | 读文本文件（1-indexed 行偏移；输出截断到 2000 行或 50KB，并给出继续读取的 offset 提示）或图片（JPEG/PNG/GIF/WebP/BMP 作为 OpenAI-compatible image part 附件发送，base64 上限 4.5 MiB） |
| `write` | `path`, `content` | 覆盖/创建文件，自动建父目录 |
| `edit` | `path`, `edits:[{oldText,newText}]` | 在原始文件上做精确替换；每个 `oldText` 必须唯一且各替换不重叠；保留 BOM 和 CRLF；兼容顶层单个 `oldText/newText` 写法 |
| `bash` | `command`, `timeout?` | `$SHELL -c`，合并 stdout/stderr，独立进程组，超时杀组；模型看到最后 2000 行/50KB，完整输出存临时文件；子进程环境会剔除名称含 `KEY`、`SECRET`、`TOKEN`、`PASSWORD` 的变量（不区分大小写） |
| `grep` | `pattern`, `path?`, `glob?`, `ignoreCase?`, `literal?`, `context?`, `limit?` | POSIX regex（或字面量）逐行搜索，遵守 `.gitignore`，跳过 `.git` 和二进制文件，长行截断 500 字符 |
| `find` | `pattern`, `path?`, `limit?` | 按 glob 查找文件/目录，遵守 `.gitignore`，输出相对路径 |
| `ls` | `path?`, `limit?` | 按名称排序列出目录，目录带 `/`，包含 dotfiles |
| `define_tool` | `name`, `description`, `scope?`, `parameters?`, `code` | 定义或替换一个自定义 LuaJIT 工具；`scope` 为 `"project"`（默认）时写入 git 根目录（非 git 目录为 cwd）的 `.soloua/tools.json`，为 `"global"` 时写入配置目录的 `tools.json`；立即加入模型工具 schema 和 codemode 的 `tools.*` |
| `codemode` | `code` | 在 fork 出的 LuaJIT 沙盒中执行脚本，见下文与 [`docs/codemode.md`](docs/codemode.md) |
| `recall` | `query?`, `index?`, `offset?`, `limit?` | 仅在上下文压缩后可用：按关键词搜索完整历史，或按 `#index` 读取单条原始消息/工具输出；`offset/limit` 分页，默认 8000 字符、上限 16000 |

截断策略：`read` 保留头部（行/字节双限）、`bash` 保留尾部，两者超过 50KB 时都会把完整内容写入 `$SOLOUA_TMPDIR` 并在提示中给出路径；`bash` 在 codemode 中返回结构化值：

```lua
{ output = "...", truncated = false, full_output_path = "...", full_output_error = "...",
  exit_code = 0, wall_time_seconds = 0.0 }
```

其中 `output` 最多 1MiB（超过时保留首尾各 512KiB，中间放省略标记，`truncated=true` 并给出 `full_output_path`）。非零退出码仍然返回结构化值（`exit_code != 0`），脚本可自行判断；超时/中断则作为工具错误抛出。

`.gitignore` 支持常见模式：`#` 注释、`!` 取反、尾 `/` 目录匹配、前导 `/` 锚定、`*.ext` 任意深度、`dir/**` 等；遍历时跳过 `.git`。

### 上下文压缩与 recall

Soloua 内置确定性的上下文压缩（不调用模型）：

- 会话文件的 `messages` 始终保留完整原始历史；`compaction` 字段保存 `summary`、`stable_prefix` 和 `first_kept_index`（以及 `tokens_before`），不会发送给 provider。
- 每次请求前按 `context_window - reserve_tokens` 计算输入预算，再按 `cut_at` 和 2% 触发余量得到 band；当前估算（system prompt + tools schema + 投影消息，按字符数 / 4 估算）超过 band 时自动 cut。`/compact` 可手动强制 cut。
- cut 在最新 user turn 不超过尾部预算 `min(25000, room / 2)` tokens（含 2.5x 超大容差）时保留其原始消息；否则从新到旧扫描到协议安全边界。边界只落在 user/assistant 消息上，不会拆开 assistant 的 `tool_calls` 与其 tool 结果。携带目标为 `base + min((room - base) / 4, before - base, 摘要上限)`：`base` 是必需的 system/tools 加保留的原始尾部，摘要使用剩余的历史额度，不再以 band 的固定比例为目标。
- 摘要由历史确定性构造：缓存稳定的 `stable_prefix` 从上次压缩的对话前缀原样开始，只追加新压缩的摘录（达到摘要预算一半时重建合并）；可变尾部包含首个与当前 user 请求（长文本保留头尾）、文件台账（read/write/edit，按最后操作倒序，最多 60 行，写/编辑失败不列）、动作台账（其他工具调用，最多 30 行，参数压平截断，bash 附最后 3 行输出尾部）、kept read（未再被写/编辑且磁盘仍匹配的最近整文件读取）、**工作集整文件**（上次 user 请求以来成功写/编辑的文件，以及读过两次以上且磁盘内容仍一致的整文件；能完整放进摘要预算才携带）、以及剩余预算内的对话摘录。所有定位符都是完整 `messages` 数组的 `#index`。
- cut 后 `recall` 工具自动出现在工具 schema、codemode 的 `tools.recall` 和 `ALL_TOOLS` 中；`/clear` 会清掉 `compaction` 并移除 `recall`。`recall({query})` 做大小写不敏感的关键词搜索（排除 recall 自身调用，最多 20 条、默认 8000 字符）；`recall({index, offset?, limit?})` 读取单条消息，超出时给出继续读取的 offset 提示。

### 自定义工具（define_tool）

模型可以随时调用 `define_tool` 把重复工作流固化成一个命名工具：

```json
{
  "name": "word_count",
  "description": "Count whitespace-separated words in text.",
  "parameters": {
    "type": "object",
    "properties": {"text": {"type": "string"}},
    "required": ["text"]
  },
  "code": "local n = 0\nfor _ in string.gmatch(args.text, \"%S+\") do n = n + 1 end\nreturn {words = n}"
}
```

- `name` 必须是合法标识符（字母/数字/下划线，字母或下划线开头，最长 64），且不能与内置工具或其他自定义工具重名/仅大小写标点不同；同一 scope 下同名自定义工具可覆盖更新。
- `scope` 为 `"project"`（默认）或 `"global"`。`project` 写入 git 根目录（非 git 目录为 cwd）的 `.soloua/tools.json`；`global` 写入配置目录的 `tools.json`，所有会话和项目都能继承。web 搜索这类可复用能力用 `global`，项目专属工作流用 `project`。
- 新工具立即写入所选 `tools.json` 并重新加载、更新 `tools` schema 并刷新 system prompt。下一次模型请求就能直接调用它，codemode 脚本也能用 `tools.<name>(args)` 调用。
- 自定义工具代码是 LuaJIT chunk，参数通过全局 table `args` 传入；可用 `tools.*`（不能调 codemode 或 store/load；cut 后包括 `tools.recall`）、`text()`、`return`、`print`/`console.*`、`exit()`、`api()` 和发现接口。它运行在同一套 fork 沙盒里，同样有 256MB 内存/16MiB 输出限制、首行 `-- @options`（可设 `timeout_ms`/`max_output_tokens`）、以及 8 层递归深度保护。
- 自定义工具直接调用的结果就是脚本主体文本（`return`/`text()` 项按行连接，console 输出附在 `<console_output>` 块中）；失败时返回带错误和工具调用摘要的错误文本。
- 自定义工具定义永远不会发送给 provider，会话文件也不保存自定义工具：`tools.json` 文件是唯一来源。加载时按以下顺序分层合并：配置目录 `tools.json`、git 根目录 `.soloua/tools.json`、cwd `.soloua/tools.json`；后面的层覆盖同名工具，因此项目工具会遮蔽全局工具。启动、`/resume`、每次成功的 `define_tool` 以及 `/refresh tools` 都会重新加载这些层。非法或冲突的条目会被忽略，`/clear` 保留自定义工具，写入失败会返回错误且不改变工具注册表。若项目工具需要共享，请把 `.soloua/tools.json` 随项目提交；在不可信仓库中运行前请先检查该文件。

## LuaJIT codemode

`codemode` 的 `code` 参数是**原始 Lua 5.1 (LuaJIT) 源码**（不是代码围栏、不是 JSON 字符串再套一层脚本，也不是 Python 或 Lua 5.2+）。系统提示和工具 schema 明确写出 Lua 5.1 规则（没有 `//`、`&`、`|`、`~`、`<<`、`>>`、`goto`、`table.unpack`；用 `bit.*` 与全局 `unpack`），语法错误也会附带一条简短的 Lua 5.1 提示。它作为 Lua chunk 执行，顶层 `return` 直接把值作为输出。

```lua
-- 示例：读文件、筛选、只把汇总返回给模型
local txt = tools.read({path = "src/main.c"})
local lines = {}
for line in txt:gmatch("[^\n]+") do
  if line:find("TODO") then lines[#lines + 1] = line end
end
return {count = #lines, lines = lines}
```

```lua
-- 示例：组合工具 + 持久化游标（只在脚本成功时提交）
local page = load("page") or 1
local r = tools.bash({command = "seq " .. page .. " " .. (page + 4)})
store("page", page + 5)
local ok, missing = pcall(function() return tools.read({path = "nope.txt"}) end)
text(r.output)
console.log("next page", page + 5, "missing?", not ok)
```

核心约定（详见 [`docs/codemode.md`](docs/codemode.md)）：

- **全局函数 / 变量**：`tools.<name>(args)`（含内置工具、`define_tool` 和自定义工具）、`text(value)`、`return value`、`print(...)`、`console.log/info/warn/error/debug(...)`、`exit()`、`store(key, value)` / `load(key)`、`api(...)`、`ALL_TOOLS`、`searchTools(query, opts)`、`describeTool(name)`、`describeNamespace(name)`。
- **首行选项**：
  ```lua
  -- @options: {"max_output_tokens": 10000, "timeout_ms": 60000}
  ```
  `max_output_tokens` 默认 10000（按 4 字符/token 估算）；`timeout_ms` 默认不设（模型自己决定是否/等多久），设置后是整个脚本（含阻塞中的 `tools.bash`）的硬截止时间。选项行必须在第一行，否则直接失败。
- **只有脚本输出回到模型**：`text()` / `return` 文本项按顺序输出（多于一个时带 `==> text N/M <==`），`print`/`console.*` 汇总到 `<console_output>` 块；嵌套工具调用的原始结果不会进入对话。
- **结果格式**：`Script completed` / `Script failed` + `Wall time X seconds` + `Output:`；失败时保留部分输出，并附 `Script error:` 和已执行工具调用摘要（工具副作用不会回滚）。
- **沙盒**：每次执行全新 Lua state；可用 base（`assert/error/ipairs/next/pairs/pcall/rawequal/rawget/rawset/select/setmetatable/getmetatable/tonumber/tostring/type/unpack/xpcall`）、`string`、`table`、`math`、`bit`；**没有** `io`、`os`、`package`、`require`、`debug`、`ffi`、`jit`、`coroutine`、`dofile/loadfile/loadstring/getfenv/setfenv`。外部世界只能通过工具访问。`print` 是安全的，只进入 `<console_output>`，不会直接污染终端。
- **限制**：256MB 内存（自定义分配器）；最多 16MiB / 100000 个输出项；store 单值 ≤ 256KiB JSON、总量 ≤ 1MiB；嵌套调用的脚本崩溃/超时不会带走主进程。
- **fork worker + JIT 开启**：每次脚本在 fork 出的独立进程中运行，父进程通过管道处理 `tools.*` 和流式输出；`timeout_ms` 或 Ctrl-C 由父进程直接 `SIGKILL` worker（Lua 沙盒内隐藏 `jit` 全局，但 LuaJIT 编译引擎保持开启）。不设 `timeout_ms` 时不主动杀 worker；模型自己决定截止时间。
- **同步工具**：`tools.*` 是同步函数调用；可以用 `pcall` 收集成功的调用。Soloua 的图片只来自 `read` 生成的附件（codemode 内嵌套 read 的附件会随外层工具结果转发）；没有独立图片工具、没有模型目录，也没有 MCP 的 namespace 对象；MCP 工具会以单个 `mcp__<server>__<tool>` 名称出现在 `tools.*`、`ALL_TOOLS` 和发现接口中，`describeNamespace()` 始终返回 `nil`。

## 会话

`.soloua_sess.json` 保存当前 session：`session_id` 会话标识（用于 `x-opencode-session` 请求头，`/new`、`/clear` 时轮换）、`name` 显示名称、模型参数、完整消息列表（含 assistant `tool_calls`、reasoning 字段、tool 结果和图片附件）、`usage` token 累计、`compaction` 压缩状态、`codemode_store` 以及当前 `tools` schema。每次消息/工具结果/store/工具 schema 变化/压缩/usage 更新后都会写盘，并镜像到 `.soloua_sessions/<session_id>.json` 供 `/resume`、`/fork` 使用。启动不会自动 resume；新的普通启动会先把之前的 `.soloua_sess.json` 保留到 `.soloua_sessions/`，再创建新会话。它包含完整对话，可能含敏感内容，**不要提交到版本控制**（仓库 `.gitignore` 已排除 `.soloua_sess.json` 和 `.soloua_sessions/`）。同一目录不要并发跑两个 `soloua`。

## 测试

```sh
make test
```

`test.sh` 运行 `tests/soloua_tests.py`：在本地启动 mock OpenAI endpoint，把模型响应脚本化，覆盖 provider 请求 schema、REPL 命令、会话恢复/清空、基础工具、`define_tool` 自定义工具（直接调用、codemode 调用、schema 更新、项目/全局 `tools.json` 分层与持久化、超时、递归保护）、LuaJIT codemode（fork worker 工具桥接、store、发现接口、选项、超时/内存/输出限制、错误格式、沙盒逃逸面、SIGINT）、bash 截断/超时、上下文配置（文件/环境变量/API context_window 与 128K 回退）、自动/手动压缩、工作集整文件携带、recall（query/index/codemode）、Agent Skills 发现与调用、hook 插件（ABI 编译、发现与覆盖、prompt 改写、pre/post 工具决策、codemode structured 脱敏、hook 工具桥接与重入隔离、turn_end 摘要、fail-open/fail-closed、超时、损坏共享库）、MCP stdio 与 Streamable HTTP server（initialize/tools/list/tools/call、headers、session id、JSON 与 SSE 响应、codemode 调用）等。无需网络和 API key。

## 故障排查

| 现象 | 原因 / 处理 |
| --- | --- |
| 编译报缺头文件或 `pkg-config` 找不到包 | 安装 libcurl / json-c / readline / LuaJIT 的开发包 |
| `Illegal instruction` | 默认 `-march=native`；用 `make CFLAGS="-Wall -Wextra -O2 -std=c99"` 重编 |
| 请求失败 | 看输出的 `--- provider error: <METHOD> <URL> -> ...` 行（含状态码/响应体/curl 原因）；再检查 `SOLOUA_ENDPOINT`（含 `/v1` 等版本前缀）、`SOLOUA_API_KEY`、`SOLOUA_MODEL`，或用 `/models` 验证 |
| 模型一直触发超时 | 调大 `SOLOUA_TIMEOUT`，或让模型把长任务放后台 `nohup ... &` 后轮询 |
| codemode 超时/内存不足 | 用 `-- @options` 调整 `timeout_ms`/`max_output_tokens`，或在脚本中过滤/聚合大结果；单脚本内存硬上限 256MB |
| 会话看起来是旧的 | 状态在 `.soloua_sess.json`；换目录、`/clear`、`/new`，或用 `/resume` 切换 |
| 无法写临时文件 | 检查 `SOLOUA_TMPDIR` 权限；`/tmp` 满时完整输出无法保存 |

## 致谢

- [Solo-C](https://github.com/luxferre/solo-c)（Luxferre，public domain）：单文件 coding agent、readline REPL、fork+curl provider shim、会话与 Ctrl-C 处理的设计来源。
- [pi](https://github.com/earendil-works/pi)（earendil-works）：codemode 的工具桥接、选项行、输出格式、发现接口、store 与限制哲学。
- [LuaJIT](https://luajit.org/)（Mike Pall）：嵌入式 Lua 运行时。

## 许可协议

Soloua 以 GNU General Public License v3.0（GPLv3）发布，详见 [`LICENSE`](LICENSE)。
