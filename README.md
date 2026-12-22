# Soloua

一个参考 [Solo-C](https://github.com/luxferre/solo-c) 的极简 coding agent，同时吸收了
[pi](https://github.com/earendil-works/pi) 的 codemode 设计哲学：**模型写一小段脚本，在沙盒里组合工具、筛选大输出，只有脚本的结果回到上下文**。

与 pi 的 codemode 的关键不同：Soloua 的 codemode 基于 **LuaJIT**（Lua 5.1 运行时），不是 QuickJS。

- 核心循环和 Solo-C 一脉相承：readline REPL、OpenAI-compatible chat-completions provider shim、工具调用循环、`.soloua_sess.json` 会话、Ctrl-C / 超时 / 子代理约定。
- 提供 pi 风格的基础工具：`read`、`write`、`edit`、`find`、`grep`、`ls`、`bash`。
- 提供 `define_tool`：模型可以在会话中定义/更新自己的 LuaJIT 工具，新工具立即出现在工具 schema 和 codemode 的 `tools.*` 中，持久化在会话里，让极简 agent 越用越强。
- 额外提供核心工具 `codemode`：嵌入 LuaJIT 的沙盒，提供 `tools.*`、`text()`、`return`、`print`/`console.*`、`exit()`、`store()`/`load()`、`api()`、`ALL_TOOLS`、`searchTools()`、`describeTool()`、结果截断/超时/内存限制/成功才提交的 store。
- `codemode` 在 fork 出的独立 LuaJIT worker 中运行：JIT 保持开启，`timeout_ms` 和 Ctrl-C 由父进程直接 kill worker 实现，不需要指令 hook。

没有框架、没有运行时依赖管理、没有守护进程：一个 C 二进制，链接 `libcurl`、`json-c`、`readline`、`LuaJIT`。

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
export SOLOUA_API_KEY=your-key-here
# 可选：export SOLOUA_ENDPOINT=https://api.kilo.ai/api/openrouter
./soloua
```

在你想让 agent 工作的目录启动。会话保存在当前目录的 `.soloua_sess.json`，所以不同目录天然隔离；删除它即可开新会话。

也可以直接给一个任务参数，跑完一轮就退出（stdout 输出答案和进度，stderr 输出 banner，适合管道/脚本）：

```sh
soloua "列出所有 TODO，并修复简单的那些" | tee report.txt
soloua '!make test'      # 直接执行 shell，退出码就是命令退出码
```

非交互模式退出码：`0` 成功，`1` 请求/模型失败，`130` Ctrl-C，`!cmd` 返回命令自己的退出码。

### 环境变量

| 变量 | 含义 | 默认值 |
| --- | --- | --- |
| `SOLOUA_API_KEY` | `Authorization: Bearer ...` | 未设置 |
| `SOLOUA_ENDPOINT` | OpenAI-compatible API base URL | `https://api.kilo.ai/api/openrouter` |
| `SOLOUA_MODEL` | 模型 ID | `kilo-auto/free` |
| `SOLOUA_REASON` | `reasoning_effort` | `high` |
| `SOLOUA_TEMP` | 采样温度 | `0.7` |
| `SOLOUA_TIMEOUT` | 单条 shell 命令默认超时（秒）；`<=0` 不限制 | `120` |
| `SOLOUA_SYSPROMPT` | 完全替换内置 system prompt | 内置 |
| `SOLOUA_TMPDIR` | 临时文件目录（bash 截断输出、codemode 完整输出） | `$TMPDIR/soloua` 或 `/tmp/soloua` |
| `NO_COLOR` | 任意值关闭 ANSI 颜色 | 未设置 |
| `SHELL` | shell 命令使用的 shell；回退 `/bin/bash`、`/bin/sh` | `$SHELL` |

启动时显式设置 `SOLOUA_MODEL` / `SOLOUA_TEMP` / `SOLOUA_REASON` 会覆盖会话文件里的对应值；否则会话文件里的设置优先。`SOLOUA_ENDPOINT`、`SOLOUA_TIMEOUT`、`SOLOUA_SYSPROMPT`、`SOLOUA_TMPDIR` 和 `SOLOUA_API_KEY` 是进程级配置；`/endpoint`、`/api_key` 只改当前进程。

### REPL 与命令

```text
> /help
> /quit
> /clear                 # 清空对话和 codemode store，保留 system prompt 和自定义工具
> /models                # 列出 endpoint 的模型
> /api_key your-key      # 设置/查看 key（不回显明文）
> /endpoint https://...  # 设置/查看 endpoint
> /temperature 0.3       # 通用模型参数：/name [value]
> !git status            # 本地 shell，不经过模型
> 长任务可以以反斜杠结尾 \
  接着写下一行
```

- 任何 `/参数` 都会按“布尔 / 整数 / 浮点 / 字符串”解析并写入会话，随请求发送给 endpoint；不带值则打印当前值。
- 行首空格开头的任务不进入 readline 历史，适合临时任务。
- Ctrl-C 不会杀掉 agent：运行命令时杀进程组并报告 130；等 API 时放弃本次请求；输入一半时清空当前行。

## 工具

模型直接可调用 9 个内置工具（外加通过 `define_tool` 定义的任意自定义工具）；codemode 脚本可调用除 `codemode` 外的所有工具（包括 `define_tool` 和自定义工具）：

| 工具 | 参数 | 行为 |
| --- | --- | --- |
| `read` | `path`, `offset?`, `limit?` | 读文本文件，1-indexed 行偏移；输出截断到 2000 行或 50KB，并给出继续读取的 offset 提示 |
| `write` | `path`, `content` | 覆盖/创建文件，自动建父目录 |
| `edit` | `path`, `edits:[{oldText,newText}]` | 在原始文件上做精确替换；每个 `oldText` 必须唯一且各替换不重叠；保留 BOM 和 CRLF；兼容顶层单个 `oldText/newText` 写法 |
| `bash` | `command`, `timeout?` | `$SHELL -c`，合并 stdout/stderr，独立进程组，超时杀组；模型看到最后 2000 行/50KB，完整输出存临时文件 |
| `grep` | `pattern`, `path?`, `glob?`, `ignoreCase?`, `literal?`, `context?`, `limit?` | POSIX regex（或字面量）逐行搜索，遵守 `.gitignore`，跳过 `.git` 和二进制文件，长行截断 500 字符 |
| `find` | `pattern`, `path?`, `limit?` | 按 glob 查找文件/目录，遵守 `.gitignore`，输出相对路径 |
| `ls` | `path?`, `limit?` | 按名称排序列出目录，目录带 `/`，包含 dotfiles |
| `define_tool` | `name`, `description`, `parameters?`, `code` | 定义或替换一个会话级自定义 LuaJIT 工具；立即加入模型工具 schema 和 codemode 的 `tools.*`，持久化到会话 |
| `codemode` | `code` | 在 fork 出的 LuaJIT 沙盒中执行脚本，见下文与 [`docs/codemode.md`](docs/codemode.md) |

截断策略和 pi 对齐：`read` 保留头部（行/字节双限）、`bash` 保留尾部，两者超过 50KB 时都会把完整内容写入 `$SOLOUA_TMPDIR` 并在提示中给出路径；`bash` 在 codemode 中返回结构化值：

```lua
{ output = "...", truncated = false, full_output_path = "...", full_output_error = "...",
  exit_code = 0, wall_time_seconds = 0.0 }
```

其中 `output` 最多 1MiB（超过时保留首尾各 512KiB，中间放省略标记，`truncated=true` 并给出 `full_output_path`）。非零退出码仍然返回结构化值（`exit_code != 0`），脚本可自行判断；超时/中断则作为工具错误抛出。

`.gitignore` 支持常见模式：`#` 注释、`!` 取反、尾 `/` 目录匹配、前导 `/` 锚定、`*.ext` 任意深度、`dir/**` 等；遍历时跳过 `.git`。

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

- `name` 必须是合法标识符（字母/数字/下划线，字母或下划线开头，最长 64），且不能与内置工具或其他自定义工具重名/仅大小写标点不同；同名自定义工具可覆盖更新。
- 新工具立即写入会话的 `custom_tools`、更新 `tools` schema 并刷新 system prompt。下一次模型请求就能直接调用它，codemode 脚本也能用 `tools.<name>(args)` 调用。
- 自定义工具代码是 LuaJIT chunk，参数通过全局 table `args` 传入；可用 `tools.*`（不能调 codemode 或 store/load）、`text()`、`return`、`print`/`console.*`、`exit()`、`api()` 和发现接口。它运行在同一套 fork 沙盒里，同样有 256MB 内存/16MiB 输出限制、首行 `-- @options`（可设 `timeout_ms`/`max_output_tokens`）、以及 8 层递归深度保护。
- 自定义工具直接调用的结果就是脚本主体文本（`return`/`text()` 项按行连接，console 输出附在 `<console_output>` 块中）；失败时返回带错误和工具调用摘要的错误文本。
- 自定义工具定义保存在 `.soloua_sess.json` 的 `custom_tools` 字段中，不会发送给 provider；`/clear` 保留自定义工具。

## LuaJIT codemode

`codemode` 的 `code` 参数是**原始 Lua 源码**（不是代码围栏、不是 JSON 字符串再套一层脚本）。它作为 Lua chunk 执行，顶层 `return` 直接把值作为输出。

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
- **同步模型 / 与 pi 的差异**：Lua 没有 Promise，`tools.*` 是同步函数调用，因此没有 `Promise.allSettled` 这样的并行原语；可以用 `pcall` 收集成功的调用。Soloua 只有文本 chat provider，没有 pi 的 `models.*`（分类/图像模型目录）和图片工具，所以也没有 `image()` 与 MCP namespace；`describeNamespace()` 始终返回 `nil`。除这些与平台相关的裁剪、以及语言/同步差异外，选项行、全局 API、store、发现接口、输出格式和限制哲学与 pi codemode 对齐。

## 会话与子代理

`.soloua_sess.json` 保存：模型参数、当前工具 schema、完整消息列表（含 assistant `tool_calls`、reasoning 字段、tool 结果）、`codemode_store` 以及 `custom_tools` 自定义工具定义。每次消息/工具结果/store/define_tool 提交后都会写盘。它包含完整对话，可能含敏感内容，**不要提交到版本控制**（仓库 `.gitignore` 已排除）。同一目录不要并发跑两个 `soloua`。

内置 system prompt 告诉模型可以把自己拆成子代理：把 `.soloua_sess.json` 复制到 `$SOLOUA_TMPDIR` 下的新目录，在那里运行

```sh
SOLOUA_ENDPOINT=... /path/to/soloua '子任务描述'
```

子代理继承模型、工具、system prompt 和会话，只向自己的会话追加；答案/进度/token 统计走 stdout，banner 走 stderr，方便用 `&` 并行且不污染主上下文。

## 测试

```sh
make test
```

`test.sh` 运行 `tests/soloua_tests.py`：在本地启动 mock OpenAI endpoint，把模型响应脚本化，覆盖 provider 请求 schema、REPL 命令、会话恢复/清空、基础工具、`define_tool` 自定义工具（直接调用、codemode 调用、schema 更新、持久化、超时、递归保护）、LuaJIT codemode（fork worker 工具桥接、store、发现接口、选项、超时/内存/输出限制、错误格式、沙盒逃逸面、SIGINT）、bash 截断/超时等。无需网络和 API key。

## 故障排查

| 现象 | 原因 / 处理 |
| --- | --- |
| 编译报缺头文件或 `pkg-config` 找不到包 | 安装 libcurl / json-c / readline / LuaJIT 的开发包 |
| `Illegal instruction` | 默认 `-march=native`；用 `make CFLAGS="-Wall -Wextra -O2 -std=c99"` 重编 |
| 请求失败 | 检查 `SOLOUA_ENDPOINT`、`SOLOUA_API_KEY`、`SOLOUA_MODEL`，或会话里用 `/models` |
| 模型一直触发超时 | 调大 `SOLOUA_TIMEOUT`，或让模型把长任务放后台 `nohup ... &` 后轮询 |
| codemode 超时/内存不足 | 用 `-- @options` 调整 `timeout_ms`/`max_output_tokens`，或在脚本中过滤/聚合大结果；单脚本内存硬上限 256MB |
| 会话看起来是旧的 | 状态在 `.soloua_sess.json`；换目录或 `/clear` |
| 无法写临时文件 | 检查 `SOLOUA_TMPDIR` 权限；`/tmp` 满时完整输出无法保存 |

## 致谢

- [Solo-C](https://github.com/luxferre/solo-c)（Luxferre，public domain）：单文件 coding agent、readline REPL、fork+curl provider shim、会话与 Ctrl-C 处理的设计来源。
- [pi](https://github.com/earendil-works/pi)（earendil-works）：codemode 的工具桥接、选项行、输出格式、发现接口、store 与限制哲学。
- [LuaJIT](https://luajit.org/)（Mike Pall）：嵌入式 Lua 运行时。
