# Soloua codemode（LuaJIT）参考

`codemode` 让模型用一小段 LuaJIT 脚本组合调用其他工具、筛选大输出、保存跨调用状态。只有脚本显式发出的内容回到模型上下文；嵌套工具调用的原始结果不会进入对话。

核心设计与 pi 的 QuickJS codemode 对齐，语言换成 LuaJIT（Lua 5.1 + `bit` 库），工具调用是同步的。下面描述 Soloua 的具体接口。

## 输入与选项行

工具参数：

```json
{"code": "<raw LuaJIT source>"}
```

`code` 是原始 Lua 源码，不是 Markdown 代码围栏。脚本作为 Lua chunk 执行，顶层 `return` 返回值会像 `text()` 一样加入输出。

脚本可以以一个选项注释行开头（必须是第一行）：

```lua
-- @options: {"max_output_tokens": 2000, "timeout_ms": 60000}
for i = 1, 100 do text("line " .. i) end
return "done"
```

- `max_output_tokens`：默认 `10000`，非负安全整数；用于截断脚本输出（按 4 字符 ≈ 1 token 估算）。
- `timeout_ms`：默认不设置（由模型自己决定是否设置和等多久）；正整数，最大 `2147483647`。是整个脚本的**硬截止时间**，包括等待中的 `tools.bash` 调用；到期时父进程直接 kill 运行脚本的 fork worker。
- 字段未知、JSON 非法、取值非法、选项行不在第一行或后面没有脚本源码，都会在运行前失败。
- 也接受 `// @options: ...` 前缀作为兼容别名；标准写法是 Lua 注释 `-- @options:`。

## 全局接口

| 全局 | 作用 |
| --- | --- |
| `tools.<name>(args)` | 调用一个工具；`args` 是一个 Lua table；同步返回结果或抛出 Lua error |
| `text(value)` | 追加一个文本输出项；字符串原样输出，其他值序列化为 JSON（table / number / boolean） |
| `return value` | 顶层 `return` 等价于追加 `text(value)`；返回多个值时按顺序各算一项 |
| `print(...)` | 同 `console.log(...)`；只进入 `<console_output>`，不会写终端 |
| `console.log/info/warn/error/debug(...)` | 追加一条 console 行到 `<console_output>`；参数以空格连接 |
| `exit()` | 立即以成功状态结束脚本，保留已经产生的输出 |
| `store(key, value)` | 保存 JSON 值到持久 store；`value == nil` 删除该 key |
| `load(key)` | 读取 store 中的值（JSON → Lua）；不存在返回 `nil` |
| `api(...)` | 查询工具声明：工具名、`{query="...", limit?, namespace?}`、或命名空间（Soloua 没有 namespace） |
| `ALL_TOOLS` | 所有可从脚本调用的工具数组：`{ {name=..., description=...}, ... }`，包含 `define_tool`、自定义工具和 cut 后的 `recall`，不含 `codemode` |
| `searchTools(query, opts?)` | 按相关性返回工具列表：`{ {name=..., description=...}, ... }`；`opts.limit` 默认 8，`opts.namespace` 在 Soloua 中无匹配时返回空表 |
| `describeTool(name)` | 返回工具的完整声明字符串；未知工具返回 `nil` |
| `describeNamespace(name)` | Soloua 无 namespace，始终返回 `nil` |

### 调用工具

`tools` 中可用的工具：`read`、`write`、`edit`、`bash`、`grep`、`find`、`ls`、`define_tool`，以及会话中定义的所有自定义工具；上下文压缩（cut）之后还会加入 `recall`。
**`codemode` 自身不可从脚本调用**（调用会报错）。工具名大小写/标点差异会回退匹配，例如 `tools.Bash` 等价于 `tools.bash`。

参数是一个 Lua table，字段与 OpenAI 工具 schema 相同：

```lua
local txt = tools.read({path = "README.md", offset = 1, limit = 80})
local res = tools.edit({
  path = "a.txt",
  edits = {
    {oldText = "old", newText = "new"},
    {oldText = "foo", newText = "bar"},
  },
})
local out = tools.bash({command = "make test", timeout = 30})
```

返回规则：

- `tools.bash(args)` 返回结构化 table，非零退出码也返回（不抛错），字段为：
  ```lua
  {
    output = "combined stdout/stderr, up to 1 MiB",
    truncated = false,               -- output 是否因超过 1 MiB 被首尾截断
    full_output_path = "...",        -- 仅当 truncated=true 且完整输出保存成功
    full_output_error = "...",       -- 仅当 truncated=true 且保存失败
    exit_code = 0,
    wall_time_seconds = 0.0,
  }
  ```
  `output` 超过 1MiB 时保留首尾各 512KiB，中间插入 `[... N bytes omitted ...]`。bash 超时或被 Ctrl-C 中断属于工具执行失败，会抛 Lua error（没有结构化返回值）。
- 其他工具（`read`/`write`/`edit`/`grep`/`find`/`ls`，以及 cut 后的 `recall`）返回文本字符串。
- 工具验证失败、文件不存在、正则非法、工具超时等会抛出 Lua error，错误文本就是工具错误文本。可以用 `pcall` 捕获并继续：

```lua
local ok, value = pcall(function() return tools.read({path = "missing.txt"}) end)
local ls = tools.ls({path = "."})
return {ok = ok, err = value, ls = ls}
```

每次工具调用是真实的、即时的，失败不会回滚已经发生的副作用。

### 压缩后的 recall

上下文压缩后，模型工具列表和 codemode 的 `tools.*` / `ALL_TOOLS` 会多出原生工具 `recall`（未压缩时不存在，调用会报错）：

```lua
local hit = tools.recall({query = "retry token refresh"})
local raw = tools.recall({index = 12, offset = 0, limit = 2000})
```

- `query`：大小写不敏感的关键词，在完整原始历史（user/assistant 文本、assistant 工具调用参数、tool 输出）里搜索；排除 recall 自身的调用和结果。最多返回 20 条匹配片段，默认 8000 字符、上限 16000 字符。
- `index`：完整 `messages` 数组的 0-based 下标（摘要/台账里的 `#N`；`#0` 是 system，可读范围从 `#1` 开始）；`offset` / `limit` 按字符分页，超出时返回继续读取的 offset 提示。
- 返回文本中的 `#N` 可以直接再传给 `recall({index=N})`。

### 自定义工具

模型可以直接调用 `define_tool`，也可以在 codemode 里调用 `tools.define_tool(args)`，定义或替换一个会话级 LuaJIT 工具：

```lua
-- define_tool 的 code 在独立沙盒里执行，参数在全局 args 中
local s = tools.read({path = args.path})
return "len=" .. #s
```

- 定义字段：`name`（合法标识符，不能覆盖内置工具）、`description`、`parameters`（JSON Schema object）、`code`。
- 定义成功后立即写入 `SSN.custom_tools`、刷新工具 schema 和 system prompt，下一次模型请求就能直接调用；codemode 的 `tools.*` / `ALL_TOOLS` / 发现接口也会包含它（当前正在运行的脚本使用启动时的工具快照，新工具从下一次调用生效）。
- 自定义工具具备与 codemode 相同的沙盒限制、fork worker、JIT 开关、内存/输出限制和首行 `-- @options`（`timeout_ms` / `max_output_tokens`）；没有 `store`/`load`，不能调 `codemode`，递归深度上限 8。
- 直接调用自定义工具时，返回文本是脚本的 `return`/`text()` 项按行拼接，console 输出附在 `<console_output>` 块中；未产生输出时为 `(no output)`。失败时返回错误文本、已产生的部分输出和工具调用摘要。

### 发现接口示例

```lua
-- 完整声明
local bash_doc = api("bash")
-- 按关键词搜索，返回最相关的工具声明
local help = api({query = "edit replace text", limit = 3})
-- 一次查多个
local docs = api("read", "ls")
-- 遍历所有可调用工具名
local names = {}
for _, t in ipairs(ALL_TOOLS) do names[#names + 1] = t.name end
return {bash_doc = bash_doc, help = help, docs = docs, names = table.concat(names, ",")}
```

声明格式为注释化的工具说明 + Lua/TS 风格签名，例如：

```
-- Read the contents of a file...
tools.read(args: { path: string, offset?: number, limit?: number }): string
```

## 输出格式

成功：

```text
Script completed
Wall time 0.1 seconds
Output:
<输出内容>
```

失败：

```text
Script failed
Wall time 0.1 seconds
Output:
<已产生的部分输出>

Script error:
<错误与 traceback>

Tool calls made before the failure (they are not undone): read (ok), edit (error)
```

- `text()` / `return` 组成的文本项按顺序输出。多于一个文本项时，每项前有 `==> text N/M <==` 行。
- `print` / `console.*` 的所有行集中放在最后：
  ```text
  <console_output>
  hi 2
  p
  </console_output>
  ```
- `exit()` 之后的代码不再执行，状态是 `Script completed`。
- 如果脚本输出超过 `max_output_tokens`，文本主体会被首尾截断：

  ```text
  Warning: truncated output (original token count: 1234)
  Total output lines: 200

  <保留的开头>…N tokens truncated…<保留的结尾>

  [Full output: /path/to/soloua-codemode-....txt (read with offset/limit)]
  ```

  完整输出写入 `$SOLOUA_TMPDIR`；保存失败时会改为提示原因。

## 持久 store

```lua
store("cursor", {page = 3, ids = {10, 20}})
local cur = load("cursor")       -- {page = 3, ids = {10, 20}}
store("cursor", nil)             -- 删除
```

- 键必须是字符串；值必须可序列化为 JSON。Lua table 为空时序列化为 `{}`；键为连续正整数 `1..n` 时序列化为 JSON 数组。
- 单值 ≤ 262144 字符 JSON；全部值合计 ≤ 1048576 字符 JSON。
- **只有脚本成功时才提交 store 写入**；脚本失败（抛错、语法错误、超时、中断）时，本次 `store()` 修改全部丢弃。
- 成功提交的 store 保存在会话文件的 `codemode_store` 字段里，下一次 `codemode` 调用（包括重启后的会话）可 `load` 到；该字段不会发送给 chat endpoint。
- `/clear` 会清空 store，但保留 `custom_tools` 自定义工具。

## 限制与沙盒

- **内存**：每次脚本一个全新 `lua_State`，自定义分配器限制 256MB；超出时抛出 `not enough memory`，脚本失败。
- **输出**：`text()`、`return` 值和 `console` 调用合计上限 16MiB 字符、100000 项；超过时脚本失败并保留部分输出。
- **时间与进程**：每次脚本在 fork 出的独立 LuaJIT worker 中执行。父进程通过管道同步响应 `tools.*`，流式收集输出；`timeout_ms` 到期或收到 Ctrl-C 时父进程直接 `SIGKILL` worker 并 `waitpid` 回收，不需要指令 hook，也不关闭 JIT（LuaJIT 编译引擎保持开启）。不设 `timeout_ms` 就没有主动截止时间（Ctrl-C 仍可中断）；嵌套的 `tools.*` 调用（包括阻塞的 `bash` 和自定义工具）都会受外层剩余截止时间约束。
- **沙盒环境**：每次脚本使用独立环境表，`_G` 指向该环境；不暴露 `io`、`os`、`package`、`require`、`debug`、`ffi`、`jit`、`coroutine`、`dofile`、`loadfile`、`loadstring`、`getfenv`、`setfenv`、`collectgarbage`、`newproxy`，并移除 `string.dump`。JIT 引擎开启，但 Lua 全局 `jit` 表不可见。
- **可用标准库**：安全 base 子集、`string`、`table`、`math`、`bit`。
- **同步工具 / 无并行原语**：`tools.*` 是同步函数调用；Lua 没有 Promise，所以不提供 `Promise.allSettled` 等价物。可以用 `pcall` 包住每次调用保留成功结果。阻塞的 `tools.bash` 会被剩余脚本超时截断，不会超过 `timeout_ms`。
- **不能嵌套 codemode**：脚本内没有 `tools.codemode`。自定义工具同理；自定义工具之间可互相调用（受 8 层深度限制）。

## 与 pi codemode 的对应与差异

相同/对应：

- 原始源码输入 + 首行 `@options`（`max_output_tokens` / `timeout_ms`），错误选项在运行前拒绝。
- `tools.*` 工具桥接、仅脚本输出回到模型、`text()`/`return` 文本项编号、`<console_output>`、`exit()`、成功/失败结果头与 wall time、失败保留部分输出与工具调用摘要。
- `store()`/`load()` 跨调用保存、只在成功时提交、大小限制。
- `api()`、`ALL_TOOLS`、`searchTools()`、`describeTool()`、`describeNamespace()` 发现接口。
- 内存上限、输出上限、硬超时、无文件/网络/计时器 API、脚本不能调用 codemode。

因语言与 Soloua 的极简范围而不同的地方：

- 语言是 LuaJIT（Lua 5.1）而非 QuickJS JavaScript；顶层 `return` 可返回多个值，`print` 作为 `console.log` 的安全别名。
- `tools.*` 同步调用，没有 JS 的 Promise / `Promise.allSettled` 并行。
- 脚本在 fork worker 中运行并保持 JIT 开启；超时/Ctrl-C 通过父进程 kill worker 实现，而不是 count hook。
- 没有 `models.*`（Soloua 没有分类/图像模型目录）、没有 `image()`（工具返回文本，provider shim 是纯文本 chat）、没有 MCP namespace；`describeNamespace()` 返回 `nil`。
- 结果里的工具声明签名采用 Lua/TS 混合风格，说明文字与参数要求与工具 schema 一致。
