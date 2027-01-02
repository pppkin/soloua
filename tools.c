/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "soloua.h"
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <regex.h>
#include <ctype.h>
#include <strings.h>
#include <math.h>
#include <limits.h>

/* ------------------------------------------------------------------------- */
/* Tool definitions and schemas                                              */

static const char READ_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"path\":{\"type\":\"string\",\"description\":\"Path to the file to read (relative or absolute)\"},"
  "\"offset\":{\"type\":\"number\",\"description\":\"Line number to start reading from (1-indexed)\"},"
  "\"limit\":{\"type\":\"number\",\"description\":\"Maximum number of lines to read\"}},"
  "\"required\":[\"path\"]}";
static const char WRITE_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"path\":{\"type\":\"string\",\"description\":\"Path to the file to write (relative or absolute)\"},"
  "\"content\":{\"type\":\"string\",\"description\":\"Content to write to the file\"}},"
  "\"required\":[\"path\",\"content\"]}";
static const char EDIT_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"path\":{\"type\":\"string\",\"description\":\"Path to the file to edit (relative or absolute)\"},"
  "\"edits\":{\"type\":\"array\",\"description\":\"One or more targeted replacements. Each edit is matched against the original file, not incrementally. Do not include overlapping or nested edits. If two changes touch the same block or nearby lines, merge them into one edit instead.\","
  "\"items\":{\"type\":\"object\",\"properties\":{"
  "\"oldText\":{\"type\":\"string\",\"description\":\"Exact text for one targeted replacement. It must be unique in the original file and must not overlap with any other edits[].oldText in the same call.\"},"
  "\"newText\":{\"type\":\"string\",\"description\":\"Replacement text for this targeted edit.\"}},"
  "\"required\":[\"oldText\",\"newText\"]}}},"
  "\"required\":[\"path\",\"edits\"]}";
static const char BASH_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"command\":{\"type\":\"string\",\"description\":\"Shell command to execute\"},"
  "\"timeout\":{\"type\":\"number\",\"description\":\"Timeout in seconds (optional, defaults to SOLOUA_TIMEOUT)\"}},"
  "\"required\":[\"command\"]}";
static const char GREP_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"pattern\":{\"type\":\"string\",\"description\":\"Search pattern (regex or literal string)\"},"
  "\"path\":{\"type\":\"string\",\"description\":\"Directory or file to search (default: current directory)\"},"
  "\"glob\":{\"type\":\"string\",\"description\":\"Filter files by glob pattern relative to path, e.g. 'src/**/*.ts'. Without '/', e.g. '*.ts', it matches file names at any depth\"},"
  "\"ignoreCase\":{\"type\":\"boolean\",\"description\":\"Case-insensitive search (default: false)\"},"
  "\"literal\":{\"type\":\"boolean\",\"description\":\"Treat pattern as literal string instead of regex (default: false)\"},"
  "\"context\":{\"type\":\"number\",\"description\":\"Number of lines to show before and after each match (default: 0)\"},"
  "\"limit\":{\"type\":\"number\",\"description\":\"Maximum number of matches to return (default: 100)\"}},"
  "\"required\":[\"pattern\"]}";
static const char FIND_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"pattern\":{\"type\":\"string\",\"description\":\"Glob pattern relative to the search directory, e.g. 'src/**/*.ts'. Without '/', e.g. '*.ts', it matches file names at any depth\"},"
  "\"path\":{\"type\":\"string\",\"description\":\"Directory to search in (default: current directory)\"},"
  "\"limit\":{\"type\":\"number\",\"description\":\"Maximum number of results (default: 1000)\"}},"
  "\"required\":[\"pattern\"]}";
static const char LS_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"path\":{\"type\":\"string\",\"description\":\"Directory to list (default: current directory)\"},"
  "\"limit\":{\"type\":\"number\",\"description\":\"Maximum number of entries (default: 500)\"}}}";
static const char CODEMODE_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"code\":{\"type\":\"string\",\"description\":\"Raw Lua 5.1 (LuaJIT) source, not Python or Lua 5.2+ syntax: no //, &, |, ~, <<, >>, goto, or table.unpack; use /, bit.*, and global unpack.\"}},"
  "\"required\":[\"code\"]}";
static const char SUBAGENT_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"prompt\":{\"type\":\"string\",\"description\":\"Complete, self-contained task brief. The subagent starts with a fresh context and sees only this text.\"},"
  "\"session\":{\"type\":\"string\",\"description\":\"Subagent session id (from a previous subagent result line `session: <id>`) to resume: its messages become the subagent's context.\"},"
  "\"model\":{\"type\":\"string\",\"description\":\"Model id for the subagent. A fresh session without model uses the parent's model; a resumed session without model keeps the session's saved model. The choice persists in the session.\"},"
  "\"tools\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Allowlist of tool names for this run only. Omit for every tool except subagent. Unknown names are an error.\"}},"
  "\"required\":[\"prompt\"]}";
static const char RECALL_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"query\":{\"type\":\"string\",\"description\":\"Case-insensitive keyword to search in original messages and tool output\"},"
  "\"index\":{\"type\":\"number\",\"description\":\"Message index (#N) to read from the full history\"},"
  "\"offset\":{\"type\":\"number\",\"description\":\"Character offset for an index read\"},"
  "\"limit\":{\"type\":\"number\",\"description\":\"Maximum characters to return (default 8000, max 16000)\"}}}";
static const char DEFINE_TOOL_PARAMS[] =
  "{\"type\":\"object\",\"properties\":{"
  "\"name\":{\"type\":\"string\",\"description\":\"Unique tool name: letters, digits and underscores, starting with a letter or underscore; cannot shadow a built-in tool.\"},"
  "\"description\":{\"type\":\"string\",\"description\":\"What the tool does and when to use it.\"},"
  "\"scope\":{\"type\":\"string\",\"enum\":[\"project\",\"global\"],\"description\":\"Where to save the tool. \\\"project\\\" (default) writes .soloua/tools.json at the git root (or cwd outside git); \\\"global\\\" writes tools.json in the config dir so every session and project inherits it.\"},"
  "\"parameters\":{\"type\":\"object\",\"description\":\"JSON Schema object (type object) describing the tool arguments. Defaults to an empty object schema.\"},"
  "\"code\":{\"type\":\"string\",\"description\":\"Lua 5.1 (LuaJIT) source for the tool, not Python or Lua 5.2+ syntax: no //, &, |, ~, <<, >>, goto, or table.unpack; use /, bit.*, and global unpack. Receives arguments in global table args. Return the result (string as-is, other values JSON), or emit text()/print/console. First-line -- @options can set timeout_ms and max_output_tokens.\"}},"
  "\"required\":[\"name\",\"description\",\"code\"]}";

static const char CODEMODE_DESC[] =
  "Run Lua 5.1 (LuaJIT) in a sandbox: the input is raw Lua 5.1 source (not JSON, no code fence, not Python or Lua 5.2+; no `//`, `&`, `|`, `~`, `<<`, `>>`, `goto`, or `table.unpack`, use `/`, `bit.*`, and global `unpack`) executed as a chunk; a top-level `return` returns a value. "
  "Tools are `tools.<name>(args)`: every tool offered to you except `codemode` (including `define_tool` and custom tools). Arguments are one Lua table; calls are synchronous. "
  "`tools.bash(args)` returns a table `{ output, truncated, full_output_path?, full_output_error?, exit_code, wall_time_seconds }`; the other tools return text strings. "
  "A failed call raises a Lua error, use `pcall` to keep the results of calls that succeed. "
  "Only what you emit with `text()`, `return`, or `print`/`console.*` comes back, so filter, join and count inside the script. "
  "Globals: `tools.<name>(args)`, `text(value)`, `print(...)`, `console.log/info/warn/error/debug(...)`, `exit()`, `store(key, value)`/`load(key)` across calls, "
  "`api(...)`, `ALL_TOOLS`, `searchTools(query, opts)`, `describeTool(name)`, `describeNamespace(name)`. "
  "Libraries: base, string, table, math, bit; no io, os, package, require, debug, ffi or jit. "
  "Runs in a forked LuaJIT worker with JIT enabled; an optional first line sets options: `-- @options: {\"max_output_tokens\": 10000, \"timeout_ms\": 60000}`. "
  "timeout_ms kills the worker at the deadline; omit it for no deadline. See docs/codemode.md for the reference.";

static const TOOL_DEF DEFS[] = {
  { "read", "Read the contents of a file. Supports text files and images (jpg, png, gif, webp, bmp); images are sent as attachments. For text files, output is truncated to 2000 lines or 50KB (whichever is hit first). Use offset/limit for large files. When you need the full file, continue with offset until complete.",
    "Use read to examine files instead of cat or sed.", READ_PARAMS, "string" },
  { "write", "Write content to a file. Creates the file if it doesn't exist, overwrites if it does. Automatically creates parent directories.",
    "Use write only for new files or complete rewrites.", WRITE_PARAMS, "string" },
  { "edit", "Edit a single file using exact text replacement. Every edits[].oldText must match a unique, non-overlapping region of the original file. If two changes affect the same block or nearby lines, merge them into one edit instead of emitting overlapping edits. Do not include large unchanged regions just to connect distant changes.",
    "Use edit for targeted changes. Batch changes to one file in a single call.\nEach edits[].oldText must exactly and uniquely match the original file. Keep matches short and non-overlapping; merge nearby changes without including large unchanged regions.",
    EDIT_PARAMS, "string" },
  { "bash", "Execute a bash command in the current working directory. Returns stdout and stderr. Output is truncated to last 2000 lines or 50KB (whichever is hit first). If truncated, full output is saved to a temp file. Optionally provide a timeout in seconds.",
    "Use the dedicated read/write/edit/grep/find/ls tools for file work; use bash for commands, builds and tests.",
    BASH_PARAMS, "{ output: string, truncated: boolean, full_output_path?: string, full_output_error?: string, exit_code: number, wall_time_seconds: number }" },
  { "grep", "Search file contents for a pattern. Returns matching lines with file paths and line numbers. Respects .gitignore. Output is truncated to 100 matches or 50KB (whichever is hit first). Long lines are truncated to 500 chars.",
    NULL, GREP_PARAMS, "string" },
  { "find", "Search for files by glob pattern. Returns matching file paths relative to the search directory. Respects .gitignore. Output is truncated to 1000 results or 50KB (whichever is hit first).",
    NULL, FIND_PARAMS, "string" },
  { "ls", "List directory contents. Returns entries sorted alphabetically, with '/' suffix for directories. Includes dotfiles. Output is truncated to 500 entries or 50KB (whichever is hit first).",
    NULL, LS_PARAMS, "string" },
  { "define_tool", "Define or replace a custom Lua 5.1 (LuaJIT) tool. scope \"project\" (default) saves it in .soloua/tools.json at the git root (or cwd outside git) for this project; scope \"global\" saves it in the user tools.json in the config dir so every session and project inherits it. The new tool is immediately added to the current tool list and to codemode's tools.<name>(args) for future calls. Its script runs in the sandbox (no store/load, no codemode) with the call arguments in global table args; return the result (string as-is, other values JSON) or emit text()/print/console. An optional first line -- @options can set timeout_ms and max_output_tokens. parameters is a JSON Schema object.",
    "Use define_tool to turn a repeated workflow into a reusable named tool; use scope \"global\" for reusable cross-project capabilities such as web search, and scope \"project\" for project-specific tools. Custom tools are available inside codemode scripts.",
    DEFINE_TOOL_PARAMS, "string" },
  { "codemode", CODEMODE_DESC,
    "Use codemode to batch independent tool calls, chain them, or filter large output, instead of many separate calls.",
    CODEMODE_PARAMS, NULL },
  { "subagent", "Delegate a self-contained task to a subagent: a fresh agent turn with its own system prompt, messages, compaction and pinned session file, whose progress streams back as nested events. Returns the subagent's final reply and a `session: <id>` line; pass that id as `session` to continue the same subagent later. A subagent can override model and tool scope per call but cannot call subagent itself.",
    "Use subagent to keep a big side task out of your context and to pair a strong planning model with a cheaper model that iterates. Put the whole brief in prompt: the subagent sees nothing of this conversation. Resume its session id instead of restating the task when more iterations are needed.",
    SUBAGENT_PARAMS, "string" },
  { "recall", "Read the original conversation history that was compacted out of the current context. Search with query, or read one message by index (#N from the summary/ledger); offset/limit page through a message. Only available after context compaction.",
    NULL, RECALL_PARAMS, "string" }
};

int tool_def_count(void) { return (int)(sizeof DEFS / sizeof DEFS[0]); }

/* Active custom tools from the tools.json layer merge. Runtime only: sessions
   never store custom tool definitions. */
static json_object *CUSTOM_ACTIVE;

static json_object *tool_custom_array(int create) {
  if(CUSTOM_ACTIVE && json_object_get_type(CUSTOM_ACTIVE) == json_type_array) return CUSTOM_ACTIVE;
  if(!create) return 0;
  if(CUSTOM_ACTIVE) json_object_put(CUSTOM_ACTIVE);
  CUSTOM_ACTIVE = json_object_new_array();
  return CUSTOM_ACTIVE;
}

static json_object *tool_custom_find(const char *name) {
  if(!name) return 0;
  json_object *a = tool_custom_array(0);
  if(!a) return 0;
  for(size_t i = 0; i < json_object_array_length(a); i++) {
    json_object *d = json_object_array_get_idx(a, (int)i);
    if(!d || json_object_get_type(d) != json_type_object) continue;
    const char *n = GS(d, "name");
    if(n && !strcmp(n, name)) return d;
  }
  return 0;
}

int tool_custom_count(void) {
  json_object *a = tool_custom_array(0);
  return a ? (int)json_object_array_length(a) : 0;
}

/* ------------------------------------------------------------------------- */
/* Persistent custom tool registry                                           */

static const char TOOLS_FILE[] = "tools.json";
static const char PROJECT_DIR[] = ".soloua";
static int valid_tool_name(const char *s);
static int normalized_eq(const char *norm, const char *name);

static const char *custom_scope(const char *scope) {
  if(!scope || !*scope) return "project";
  if(!strcmp(scope, "project") || !strcmp(scope, "global")) return scope;
  return 0;
}

static char *custom_tools_path_in(const char *base) {
  if(!base || !*base) return 0;
  char *d = path_join(base, PROJECT_DIR);
  char *p = path_join(d, TOOLS_FILE);
  free(d);
  return p;
}

/* Project tools live at the git root (or cwd outside git). */
static char *custom_store_path(const char *scope) {
  if(scope && !strcmp(scope, "global")) return config_path(TOOLS_FILE);
  char cwd[4096];
  if(!getcwd(cwd, sizeof cwd)) return 0;
  char *root = find_git_root(cwd);
  char *p = custom_tools_path_in(root ? root : cwd);
  free(root);
  return p;
}

static json_object *custom_arr_find_named(json_object *arr, const char *name) {
  if(!arr || !name) return 0;
  for(size_t i = 0; i < json_object_array_length(arr); i++) {
    json_object *d = json_object_array_get_idx(arr, (int)i);
    if(!d || json_object_get_type(d) != json_type_object) continue;
    const char *n = GS(d, "name");
    if(n && !strcmp(n, name)) return d;
  }
  return 0;
}

static json_object *custom_params_owned(json_object *pin, int *err) {
  if(err) *err = 0;
  if(!pin) {
    json_object *p = json_tokener_parse("{\"type\":\"object\",\"properties\":{}}");
    return p ? p : json_object_new_object();
  }
  if(json_object_get_type(pin) != json_type_object) { if(err) *err = 1; return 0; }
  json_object *p = json_object_get(pin);
  json_object *tv = G(p, "type");
  if(tv) {
    if(json_object_get_type(tv) != json_type_string || strcmp(json_object_get_string(tv), "object")) {
      json_object_put(p);
      if(err) *err = 2;
      return 0;
    }
  } else A(p, "type", S("object"));
  return p;
}

/* params is stolen. Replaces a same-named definition in place. */
static void custom_arr_set(json_object *arr, const char *name, const char *desc,
                           json_object *params, const char *code) {
  json_object *def = json_object_new_object();
  A(def, "name", S(name));
  A(def, "description", S(desc));
  A(def, "parameters", params);
  A(def, "code", S(code));
  for(size_t i = 0; i < json_object_array_length(arr); i++) {
    json_object *d = json_object_array_get_idx(arr, (int)i);
    const char *n = d && json_object_get_type(d) == json_type_object ? GS(d, "name") : 0;
    if(n && !strcmp(n, name)) {
      json_object_array_put_idx(arr, (int)i, def);
      return;
    }
  }
  json_object_array_add(arr, def);
}

/* Built-in > MCP > custom precedence, matching the original conflict checks. */
static int custom_name_conflicts(const char *name, const char *norm, const char **kind) {
  int best = 0;
  const char *who = 0;
  int n = tool_catalog_count();
  for(int i = 0; i < n; i++) {
    TOOL_ENTRY e;
    if(!tool_catalog_get(i, &e)) continue;
    if(e.source == TOOL_SRC_CUSTOM && !strcmp(e.name, name)) continue;
    if(!normalized_eq(norm, e.name)) continue;
    int k = e.source == TOOL_SRC_BUILTIN ? 1 : e.source == TOOL_SRC_MCP ? 2 : 3;
    if(!best || k < best) { best = k; who = e.name; }
  }
  if(best && kind) *kind = who;
  return best;
}

static json_object *custom_read_file(const char *path) {
  if(!path) return 0;
  size_t len = 0;
  int err = 0;
  char *data = read_file_all(path, &len, &err);
  if(!data) return 0;
  json_object *o = json_tokener_parse(data);
  free(data);
  if(!o) return 0;
  if(json_object_get_type(o) != json_type_array) { json_object_put(o); return 0; }
  return o;
}

static int custom_write_file(const char *path, json_object *arr, char **err_out) {
  if(err_out) *err_out = 0;
  if(!path) {
    if(err_out) *err_out = xstrdup("no target tools.json path");
    return 0;
  }
  const char *j = json_object_to_json_string_ext(arr, JSON_C_TO_STRING_PRETTY);
  if(!j) {
    if(err_out) *err_out = xstrdup("cannot serialize custom tools");
    return 0;
  }
  int ok = write_file_all(path, j, strlen(j), 1) == 0;
  if(!ok && err_out) {
    int e = errno;
    BUF b; bg(&b);
    bf(&b, "cannot write %s: %s", path, strerror(e));
    *err_out = b.p;
  }
  return ok;
}

static int custom_save_def(const char *path, const char *name, const char *desc,
                           json_object *params, const char *code, char **err_out) {
  json_object *g = custom_read_file(path);
  if(!g) g = json_object_new_array();
  custom_arr_set(g, name, desc, json_object_get(params), code);
  int ok = custom_write_file(path, g, err_out);
  json_object_put(g);
  return ok;
}

/* Overlay a tools.json file onto the active session definitions. Later layers
   (project over session, cwd over root, both over global) win on same names. */
static void custom_merge_file(json_object *arr, const char *path) {
  json_object *g = custom_read_file(path);
  if(!g) return;
  for(size_t i = 0; i < json_object_array_length(g); i++) {
    json_object *d = json_object_array_get_idx(g, (int)i);
    if(!d || json_object_get_type(d) != json_type_object) continue;
    const char *name = GS(d, "name");
    const char *desc = GS(d, "description");
    const char *code = GS(d, "code");
    if(!valid_tool_name(name) || !desc || !*desc || !code) continue;
    int nonblank = 0;
    for(const char *p = code; *p; p++) if(!isspace((unsigned char)*p)) { nonblank = 1; break; }
    if(!nonblank) continue;
    char norm[128];
    normalize_name(name, norm, sizeof norm);
    if(custom_name_conflicts(name, norm, 0)) continue;
    int perr = 0;
    json_object *params = custom_params_owned(G(d, "parameters"), &perr);
    if(!params) continue;
    custom_arr_set(arr, name, desc, params, code);
  }
  json_object_put(g);
}

void tool_custom_load_layers(void) {
  json_object *old = CUSTOM_ACTIVE;
  CUSTOM_ACTIVE = json_object_new_array();
  json_object *arr = CUSTOM_ACTIVE;
  if(!arr) {
    if(old) json_object_put(old);
    return;
  }
  char *gp = config_path(TOOLS_FILE);
  if(gp) {
    custom_merge_file(arr, gp);
    free(gp);
  }
  char cwd[4096];
  if(getcwd(cwd, sizeof cwd)) {
    char *root = find_git_root(cwd);
    if(root) {
      char *rp = custom_tools_path_in(root);
      if(rp) {
        custom_merge_file(arr, rp);
        free(rp);
      }
    }
    if(!root || strcmp(root, cwd)) {
      char *cp = custom_tools_path_in(cwd);
      if(cp) {
        custom_merge_file(arr, cp);
        free(cp);
      }
    }
    free(root);
  }
  if(old) json_object_put(old);
}

static void schema_append(json_object *arr, const char *name, const char *desc, json_object *params) {
  json_object *fn = json_object_new_object();
  A(fn, "name", S(name));
  A(fn, "description", S(desc ? desc : ""));
  A(fn, "parameters", params);
  json_object *o = json_object_new_object();
  A(o, "type", S("function"));
  A(o, "function", fn);
  json_object_array_add(arr, o);
}

/* ------------------------------------------------------------------------- */
/* Unified tool catalog                                                     */

static int builtin_entry(int i, TOOL_ENTRY *e) {
  if(i < 0 || i >= tool_def_count()) return 0;
  const TOOL_DEF *d = &DEFS[i];
  memset(e, 0, sizeof *e);
  e->name = d->name;
  e->description = d->description ? d->description : "";
  e->guidelines = d->guidelines;
  e->output_type = d->output_type;
  e->params_json = d->params_json;
  e->source = TOOL_SRC_BUILTIN;
  e->index = i;
  e->def = d;
  return 1;
}

static int custom_entry(int i, TOOL_ENTRY *e) {
  json_object *a = tool_custom_array(0);
  if(!a || i < 0 || (size_t)i >= json_object_array_length(a)) return 0;
  json_object *d = json_object_array_get_idx(a, i);
  if(!d || json_object_get_type(d) != json_type_object) return 0;
  const char *name = GS(d, "name");
  if(!name || !*name) return 0;
  const char *desc = GS(d, "description");
  json_object *p = G(d, "parameters");
  memset(e, 0, sizeof *e);
  e->name = name;
  e->description = desc ? desc : "";
  e->output_type = "string";
  e->params_json = (p && json_object_get_type(p) == json_type_object)
    ? json_object_to_json_string_ext(p, JSON_C_TO_STRING_PLAIN)
    : "{\"type\":\"object\",\"properties\":{}}";
  e->source = TOOL_SRC_CUSTOM;
  e->index = i;
  e->custom = d;
  return 1;
}

static int mcp_entry(int i, TOOL_ENTRY *e) {
  const char *name = mcp_tool_name(i);
  if(!name || !*name) return 0;
  const char *desc = mcp_tool_description(i);
  const char *pj = mcp_tool_params_json(i);
  memset(e, 0, sizeof *e);
  e->name = name;
  e->description = desc ? desc : "";
  e->output_type = "string";
  e->params_json = pj && *pj ? pj : "{\"type\":\"object\",\"properties\":{}}";
  e->source = TOOL_SRC_MCP;
  e->index = i;
  return 1;
}

int tool_catalog_count(void) {
  return tool_def_count() + tool_custom_count() + mcp_tool_count();
}

int tool_catalog_get(int idx, TOOL_ENTRY *e) {
  if(!e || idx < 0) return 0;
  int nb = tool_def_count();
  if(idx < nb) return builtin_entry(idx, e);
  idx -= nb;
  int nc = tool_custom_count();
  if(idx < nc) return custom_entry(idx, e);
  idx -= nc;
  return mcp_entry(idx, e);
}

int tool_catalog_find(const char *name, TOOL_ENTRY *e) {
  if(!name || !*name) return 0;
  int n = tool_catalog_count();
  for(int i = 0; i < n; i++) {
    TOOL_ENTRY x;
    if(!tool_catalog_get(i, &x)) continue;
    if(!strcmp(x.name, name)) {
      if(e) *e = x;
      return 1;
    }
  }
  return 0;
}

static json_object *catalog_params(const TOOL_ENTRY *e) {
  json_object *params = e->params_json ? json_tokener_parse(e->params_json) : 0;
  if(!params || json_object_get_type(params) != json_type_object) {
    if(params) json_object_put(params);
    params = json_object_new_object();
    A(params, "type", S("object"));
  }
  return params;
}

/* The catalog is the full superset; a context's scope filters what it may
   see and call: a subagent never gets the subagent tool, and an explicit
   `tools` allowlist narrows the set further. */
int tool_allowed(const char *name) {
  if(!name || !*name) return 0;
  if(!strcmp(name, "subagent") && SOLOUA_CUR && SOLOUA_CUR->subagent_depth > 0) return 0;
  if(SOLOUA_CUR && SOLOUA_CUR->tool_allow) {
    for(int i = 0; i < SOLOUA_CUR->ntool_allow; i++)
      if(!strcmp(SOLOUA_CUR->tool_allow[i], name)) return 1;
    return 0;
  }
  return 1;
}

json_object *tool_build_schema(void) {
  json_object *arr = json_object_new_array();
  int n = tool_catalog_count();
  for(int i = 0; i < n; i++) {
    TOOL_ENTRY e;
    if(!tool_catalog_get(i, &e)) continue;
    if(!tool_allowed(e.name)) continue;
    if(!strcmp(e.name, "recall") && !tuck_has_compaction()) continue;
    schema_append(arr, e.name, e.description, catalog_params(&e));
  }
  return arr;
}

int tool_collect_callable(TOOL_DEF **defs_out, char ***owned_params_out) {
  *defs_out = 0; *owned_params_out = 0;
  int total = tool_catalog_count();
  int alloc = total > 0 ? total : 1;
  TOOL_DEF *defs = calloc((size_t)alloc, sizeof *defs);
  char **owned = calloc((size_t)alloc, sizeof *owned);
  if(!defs || !owned) { free(defs); free(owned); return 0; }
  int k = 0;
  for(int i = 0; i < total; i++) {
    TOOL_ENTRY e;
    if(!tool_catalog_get(i, &e)) continue;
    if(!strcmp(e.name, "codemode")) continue;
    if(!strcmp(e.name, "subagent")) continue;
    if(!tool_allowed(e.name)) continue;
    if(!strcmp(e.name, "recall") && !tuck_has_compaction()) continue;
    defs[k].name = e.name;
    defs[k].description = e.description;
    defs[k].guidelines = e.guidelines;
    defs[k].output_type = e.output_type;
    owned[k] = xstrdup(e.params_json ? e.params_json : "{\"type\":\"object\",\"properties\":{}}");
    defs[k].params_json = owned[k];
    k++;
  }
  *defs_out = defs; *owned_params_out = owned;
  return k;
}

void tool_free_collected(TOOL_DEF *defs, char **owned, int n) {
  if(owned) for(int i = 0; i < n; i++) free(owned[i]);
  free(owned);
  free(defs);
}

void toolres_free(TOOLRES *r) {
  if(!r) return;
  free(r->text);
  r->text = 0;
  if(r->structured) { json_object_put(r->structured); r->structured = 0; }
  if(r->images) { json_object_put(r->images); r->images = 0; }
  r->is_error = 0;
  r->dispatched = 0;
}

static void terr(TOOLRES *r, const char *fmt, ...) PRINTF_FMT(2, 3);
static void terr(TOOLRES *r, const char *fmt, ...) {
  BUF b; bg(&b);
  va_list ap; va_start(ap, fmt);
  char tmp[2048];
  vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  bs(&b, tmp);
  free(r->text);
  r->text = b.p ? b.p : xstrdup("");
  r->is_error = 1;
}
static void tok(TOOLRES *r, char *text) {
  free(r->text);
  r->text = text ? text : xstrdup("");
  r->is_error = 0;
}

/* ------------------------------------------------------------------------- */
/* Shell execution (used by bash tool and REPL !cmd)                         */

static int env_name_sensitive(const char *entry) {
  const char *eq = strchr(entry, '=');
  size_t n = eq ? (size_t)(eq - entry) : strlen(entry);
  static const char *const pats[] = { "KEY", "SECRET", "TOKEN", "PASSWORD", 0 };
  for(int i = 0; pats[i]; i++) {
    size_t l = strlen(pats[i]);
    for(size_t j = 0; j + l <= n; j++)
      if(!strncasecmp(entry + j, pats[i], l)) return 1;
  }
  return 0;
}

/* Cap on captured command output: a runaway producer is killed instead of
   growing the engine's memory without bound. */
#define SHELL_OUTPUT_MAX ((size_t)8 * 1024 * 1024)

int tool_run_shell(const char *cmd, double timeout_secs, char **out, int *rc,
                   SHELL_OUTCOME *outcome, double *wall) {
  int f[2];
  pid_t k;
  BUF b; bg(&b);
  *out = 0; *rc = 1;
  if(outcome) *outcome = SHELL_OK;
  if(wall) *wall = 0;
  double started = now_mono();
  if(pipe(f)) { *out = xstrdup(""); return -1; }
  if((k = fork()) < 0) { close(f[0]); close(f[1]); *out = xstrdup(""); return -1; }
  if(!k) {
    setpgid(0, 0);
    dup2(f[1], 1);
    dup2(f[1], 2);
    close_extra_fds(f[0], f[1]);
    close(f[0]);
    close(f[1]);
    /* The command gets an empty stdin (never the engine's own input, which in
       a web pane is the broker command pipe) and default signal dispositions
       (the engine ignores SIGPIPE, and execve keeps ignored signals). */
    int dn = open("/dev/null", O_RDONLY);
    if(dn >= 0) {
      dup2(dn, 0);
      if(dn > 2) close(dn);
    }
    signal(SIGPIPE, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    extern char **environ;
    char **envp = 0;
    if(environ) {
      size_t n = 0;
      while(environ[n]) n++;
      envp = malloc((n + 1) * sizeof *envp);
      if(envp) {
        size_t j = 0;
        for(size_t i = 0; i < n; i++)
          if(!env_name_sensitive(environ[i])) envp[j++] = environ[i];
        envp[j] = 0;
      }
    }
    char *const argv[] = { SH, "-c", (char *)cmd, 0 };
    COV_DUMP();
    if(envp) execve(SH, argv, envp);
    else execl(SH, SH, "-c", cmd, (char *)0);
    _exit(127);
  }
  setpgid(k, k);
  close(f[1]);
  double deadline = timeout_secs > 0 ? started + timeout_secs : 0;
  int st = 0;
  read_fd_until(f[0], &b, deadline, SHELL_OUTPUT_MAX, &st);
  close(f[0]);
  if(st == READ_TOO_LARGE) {
    if(outcome) *outcome = SHELL_TOO_LARGE;
    *rc = 1;
    kill(-k, SIGKILL);
    waitpid_nointr(k, 0, 0);
  } else if(st == READ_INTERRUPTED) {
    if(outcome) *outcome = SHELL_INTERRUPTED;
    *rc = 130;
    kill(-k, SIGKILL);
    waitpid_nointr(k, 0, 0);
  } else if(st == READ_TIMEOUT) {
    if(outcome) *outcome = SHELL_TIMED_OUT;
    *rc = 124;
    struct timespec ts = { 0, 200000000 };
    kill(-k, SIGTERM);
    nanosleep(&ts, 0);
    kill(-k, SIGKILL);
    waitpid_nointr(k, 0, 0);
  } else {
    int ws = 0;
    if(waitpid_nointr(k, &ws, 0) < 0) *rc = 1;
    else if(WIFEXITED(ws)) *rc = WEXITSTATUS(ws);
    else if(WIFSIGNALED(ws)) *rc = 128 + WTERMSIG(ws);
    else *rc = 1;
  }
  if(wall) *wall = now_mono() - started;
  if(!b.p) { b.p = xstrdup(""); b.c = 1; b.n = 0; }
  *out = b.p;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Basic tools                                                               */

static void add_gap(BUF *out) {
  if(out->n == 0) return;
  if(out->p[out->n - 1] == '\n') ba(out, "\n", 1);
  else ba(out, "\n\n", 2);
}

static char *make_read_output(const char *path, const char *data, size_t len,
                              int has_offset, int offset, int has_limit, int limit,
                              TOOLRES *res) {
  if(len == 0) {
    if(has_offset && offset > 1) {
      terr(res, "Offset %d is beyond end of file (0 lines total)", offset);
      return 0;
    }
    return xstrdup("");
  }
  int total_lines = 0;
  for(size_t i = 0; i < len; i++) if(data[i] == '\n') total_lines++;
  if(data[len - 1] != '\n') total_lines++;
  int start = has_offset ? offset - 1 : 0;
  if(start < 0) start = 0;
  if(start >= total_lines) {
    terr(res, "Offset %d is beyond end of file (%d lines total)", offset, total_lines);
    return 0;
  }
  int end = total_lines;
  if(has_limit) {
    if(limit < 0) { terr(res, "limit must be a non-negative number"); return 0; }
    end = start + limit;
    if(end > total_lines) end = total_lines;
    if(end < start) end = start;
  }
  /* Find the byte offset of line start and of the start of the line after end. */
  size_t start_byte = 0, end_byte = len;
  int ln = 0;
  size_t pos = 0;
  while(pos <= len) {
    if(ln == start) start_byte = pos;
    if(ln == end) { end_byte = pos; break; }
    if(pos >= len) break;
    size_t e = pos;
    while(e < len && data[e] != '\n') e++;
    pos = (e < len ? e + 1 : len);
    ln++;
    if(pos >= len && ln == end) { end_byte = len; break; }
  }
  if(end_byte > len) end_byte = len;
  if(end_byte < start_byte) end_byte = start_byte;
  size_t sel_len = end_byte - start_byte;
  const char *sel = data + start_byte;
  TRUNC tr;
  truncate_head(sel, sel_len, DEFAULT_MAX_LINES, DEFAULT_MAX_BYTES, &tr);
  BUF out; bg(&out);
  if(tr.first_line_exceeds) {
    char sz[32], lim[32];
    format_size(tr.first_line_bytes, sz, sizeof sz);
    format_size(DEFAULT_MAX_BYTES, lim, sizeof lim);
    bf(&out, "[Line %d is %s, exceeds %s limit. Use bash: sed -n '%dp' %s | head -c %zu]",
       start + 1, sz, lim, start + 1, path, (size_t)DEFAULT_MAX_BYTES);
  } else {
    ba(&out, tr.content, tr.len);
    int start_disp = start + 1;
    int kept = tr.output_lines;
    int end_disp = start_disp + kept - 1;
    if(tr.truncated) {
      if(kept == 0) end_disp = start_disp - 1;
      add_gap(&out);
      if(tr.by_lines) {
        bf(&out, "[Showing lines %d-%d of %d. Use offset=%d to continue.]",
           start_disp, end_disp, total_lines, end_disp + 1);
      } else {
        char lim[32]; format_size(DEFAULT_MAX_BYTES, lim, sizeof lim);
        bf(&out, "[Showing lines %d-%d of %d (%s limit). Use offset=%d to continue.]",
           start_disp, end_disp, total_lines, lim, end_disp + 1);
      }
    } else if(has_limit && end < total_lines) {
      add_gap(&out);
      bf(&out, "[%d more lines in file. Use offset=%d to continue.]",
         total_lines - end, end + 1);
    }
  }
  trunc_free(&tr);
  return out.p ? out.p : xstrdup("");
}

/* Supported image types are detected by content, matching pi's read tool. */
#define IMAGE_MAX_B64 (4718592) /* 4.5 MiB encoded; providers cap attached images */

static unsigned int rd_be32(const unsigned char *p) {
  return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
         ((unsigned int)p[2] << 8) | (unsigned int)p[3];
}
static unsigned int rd_le16(const unsigned char *p) {
  return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}
static unsigned int rd_le32(const unsigned char *p) {
  return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
         ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}
static int has_ascii(const unsigned char *b, size_t n, size_t off, const char *s) {
  size_t l = strlen(s);
  return n >= off + l && memcmp(b + off, s, l) == 0;
}
static int png_animated(const unsigned char *b, size_t n) {
  static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
  size_t off = sizeof sig;
  while(off + 8 <= n) {
    unsigned int clen = rd_be32(b + off);
    if(has_ascii(b, n, off + 4, "acTL")) return 1;
    if(has_ascii(b, n, off + 4, "IDAT")) return 0;
    size_t next = off + 8 + (size_t)clen + 4;
    if(next <= off || next > n) return 0;
    off = next;
  }
  return 0;
}
static int png_valid(const unsigned char *b, size_t n) {
  static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
  return n >= 16 && memcmp(b, sig, 8) == 0 && rd_be32(b + 8) == 13 &&
         memcmp(b + 12, "IHDR", 4) == 0;
}
static int bmp_valid(const unsigned char *b, size_t n) {
  if(n < 26 || b[0] != 'B' || b[1] != 'M') return 0;
  unsigned int fsize = rd_le32(b + 2), pxoff = rd_le32(b + 10), dib = rd_le32(b + 14);
  if((fsize != 0 && fsize < 26) || pxoff < 14 + dib) return 0;
  if(fsize != 0 && pxoff >= fsize) return 0;
  unsigned int planes, bpp;
  if(dib == 12) {
    planes = rd_le16(b + 22); bpp = rd_le16(b + 24);
  } else if(dib >= 40 && dib <= 124) {
    if(n < 30) return 0;
    planes = rd_le16(b + 26); bpp = rd_le16(b + 28);
  } else return 0;
  return planes == 1 && (bpp == 1 || bpp == 4 || bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32);
}
static const char *detect_image_mime(const unsigned char *b, size_t n) {
  if(n >= 4 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
    return b[3] == 0xF7 ? 0 : "image/jpeg";
  if(png_valid(b, n)) return png_animated(b, n) ? 0 : "image/png";
  if(has_ascii(b, n, 0, "GIF87a") || has_ascii(b, n, 0, "GIF89a")) return "image/gif";
  if(has_ascii(b, n, 0, "RIFF") && has_ascii(b, n, 8, "WEBP")) return "image/webp";
  if(bmp_valid(b, n)) return "image/bmp";
  return 0;
}

static char *base64_encode(const unsigned char *src, size_t n) {
  static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t outlen = ((n + 2) / 3) * 4;
  char *out = malloc(outlen + 1);
  if(!out) return 0;
  size_t i = 0, o = 0;
  while(i + 2 < n) {
    unsigned int v = ((unsigned int)src[i] << 16) | ((unsigned int)src[i + 1] << 8) | src[i + 2];
    out[o++] = tab[(v >> 18) & 63];
    out[o++] = tab[(v >> 12) & 63];
    out[o++] = tab[(v >> 6) & 63];
    out[o++] = tab[v & 63];
    i += 3;
  }
  if(i < n) {
    unsigned int v = (unsigned int)src[i] << 16;
    if(i + 1 < n) v |= (unsigned int)src[i + 1] << 8;
    out[o++] = tab[(v >> 18) & 63];
    out[o++] = tab[(v >> 12) & 63];
    out[o++] = i + 1 < n ? tab[(v >> 6) & 63] : '=';
    out[o++] = '=';
  }
  out[o] = 0;
  return out;
}

static int attach_image(TOOLRES *res, const char *mime, const unsigned char *data, size_t len) {
  size_t b64len = ((len + 2) / 3) * 4;
  if(b64len > IMAGE_MAX_B64) return 0;
  char *b64 = base64_encode(data, len);
  if(!b64) return 0;
  json_object *im = json_object_new_object();
  A(im, "mime_type", S(mime));
  A(im, "data", S(b64));
  free(b64);
  if(!res->images) res->images = json_object_new_array();
  json_object_array_add(res->images, im);
  return 1;
}

static void tool_read(json_object *args, TOOLRES *res) {
  const char *path = GS(args, "path");
  if(!path || !*path) { terr(res, "read: \"path\" is required"); return; }
  int has_offset = G(args, "offset") != 0;
  int has_limit = G(args, "limit") != 0;
  int offset = has_offset ? GN(args, "offset", 1) : 1;
  int limit = has_limit ? GN(args, "limit", 0) : 0;
  if(has_offset && !is_json_number(G(args, "offset"))) {
    terr(res, "read: offset must be a number"); return;
  }
  if(has_limit && !is_json_number(G(args, "limit"))) {
    terr(res, "read: limit must be a number"); return;
  }
  size_t len = 0; int e = 0;
  char *data = read_file_all(path, &len, &e);
  if(!data) { terr(res, "Could not read file: %s: %s", path, strerror(e)); return; }
  const char *mime = detect_image_mime((const unsigned char *)data, len);
  if(mime) {
    BUF note; bg(&note);
    bf(&note, "Read image file [%s]", mime);
    if(!attach_image(res, mime, (const unsigned char *)data, len)) {
      char sz[32], lim[32];
      format_size(len, sz, sizeof sz);
      format_size(IMAGE_MAX_B64, lim, sizeof lim);
      bf(&note, "\n[Image file is %s raw; base64 attachment exceeds %s limit]", sz, lim);
    }
    free(data);
    tok(res, note.p ? note.p : xstrdup(""));
    return;
  }
  char *out = make_read_output(path, data, len, has_offset, offset, has_limit, limit, res);
  free(data);
  if(!out) return;
  tok(res, out);
}

static void tool_write(json_object *args, TOOLRES *res) {
  const char *path = GS(args, "path");
  const char *content = GS(args, "content");
  if(!path || !*path) { terr(res, "write: \"path\" is required"); return; }
  if(!content) { terr(res, "write: \"content\" is required"); return; }
  if(write_file_all(path, content, strlen(content), 1) != 0) {
    terr(res, "Could not write file: %s: %s", path, strerror(errno));
    return;
  }
  BUF b; bg(&b);
  bf(&b, "Successfully wrote to %s", path);
  tok(res, b.p);
}

static int count_occurrences(const char *hay, size_t hlen, const char *needle, size_t nlen, size_t *first) {
  int count = 0;
  if(nlen == 0 || nlen > hlen) return 0;
  const char *p = hay, *end = hay + hlen;
  while((size_t)(end - p) >= nlen) {
    const char *hit = memmem(p, (size_t)(end - p), needle, nlen);
    if(!hit) break;
    if(count == 0 && first) *first = (size_t)(hit - hay);
    count++;
    p = hit + 1;
  }
  return count;
}

typedef struct { const char *oldtext; size_t start, oldlen, newlen; char *newtext; int idx; } EDIT_ITEM;
static int edit_cmp(const void *a, const void *b) {
  const EDIT_ITEM *x = a, *y = b;
  if(x->start < y->start) return -1;
  if(x->start > y->start) return 1;
  return x->idx - y->idx;
}

static json_object *edit_normalize_input(json_object *args, TOOLRES *res) {
  json_object *edits = G(args, "edits");
  json_object *owned = 0;
  if(edits && json_object_get_type(edits) == json_type_string) {
    json_object *p = json_tokener_parse(json_object_get_string(edits));
    if(p) { owned = p; edits = p; }
  }
  if(edits && json_object_get_type(edits) == json_type_object &&
     G(edits, "oldText") && G(edits, "newText")) {
    json_object *arr = json_object_new_array();
    json_object_array_add(arr, json_object_get(edits));
    if(owned) json_object_put(owned);
    owned = arr;
    edits = arr;
  }
  /* Legacy single-edit form: path + oldText + newText. */
  if((!edits || json_object_get_type(edits) != json_type_array) && GS(args, "oldText") && GS(args, "newText")) {
    json_object *e = json_object_new_object();
    A(e, "oldText", S(GS(args, "oldText")));
    A(e, "newText", S(GS(args, "newText")));
    if(owned) json_object_put(owned);
    owned = json_object_new_array();
    json_object_array_add(owned, e);
    edits = owned;
  }
  if(!edits || json_object_get_type(edits) != json_type_array || json_object_array_length(edits) == 0) {
    terr(res, "Edit tool input is invalid. edits must contain at least one replacement.");
    if(owned) json_object_put(owned);
    return 0;
  }
  return owned ? owned : json_object_get(edits);
}

/* Reads and normalizes the file, locates each edit and rejects overlaps. */
static int edit_prepare(const char *path, json_object *edits, EDIT_ITEM *items, size_t n_edits,
                        BUF *norm, char **raw_out, int *has_bom_out, int *had_crlf_out, TOOLRES *res) {
  *raw_out = 0;
  *has_bom_out = 0;
  *had_crlf_out = 0;
  for(size_t i = 0; i < n_edits; i++) {
    json_object *e = json_object_array_get_idx(edits, (int)i);
    const char *ot = GS(e, "oldText"), *nt = GS(e, "newText");
    if(!ot || !nt) { terr(res, "edit: edits[%zu] must have string oldText and newText", i); return -1; }
    if(!*ot) { terr(res, "edit: edits[%zu].oldText must not be empty", i); return -1; }
    items[i].oldtext = ot;
    items[i].newtext = xstrdup(nt);
    items[i].oldlen = strlen(ot);
    items[i].newlen = strlen(nt);
    items[i].idx = (int)i;
  }
  size_t raw_len = 0; int e = 0;
  char *raw = read_file_all(path, &raw_len, &e);
  if(!raw) { terr(res, "Could not edit file: %s: %s", path, strerror(e)); return -1; }
  *raw_out = raw;
  int has_bom = raw_len >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF;
  *has_bom_out = has_bom;
  const char *content = raw + (has_bom ? 3 : 0);
  size_t clen = raw_len - (has_bom ? 3 : 0);
  for(size_t i = 0; i + 1 < clen; i++) if(content[i] == '\r' && content[i + 1] == '\n') { *had_crlf_out = 1; break; }
  for(size_t i = 0; i < clen; i++) {
    if(content[i] == '\r' && i + 1 < clen && content[i + 1] == '\n') continue;
    ba(norm, content + i, 1);
  }
  const char *ncontent = norm->p ? norm->p : "";
  size_t nlen = norm->n;
  for(size_t i = 0; i < n_edits; i++) {
    size_t first = 0;
    int cnt = count_occurrences(ncontent, nlen, items[i].oldtext, items[i].oldlen, &first);
    if(cnt == 0) { terr(res, "edit: edits[%zu].oldText not found in %s", i, path); return -1; }
    if(cnt > 1) { terr(res, "edit: edits[%zu].oldText matches %d places in %s; make it unique", i, cnt, path); return -1; }
    items[i].start = first;
  }
  qsort(items, n_edits, sizeof *items, edit_cmp);
  for(size_t i = 1; i < n_edits; i++) {
    if(items[i].start < items[i - 1].start + items[i - 1].oldlen) {
      terr(res, "edit: edits overlap in %s", path);
      return -1;
    }
  }
  return 0;
}

static void edit_write(const char *path, const char *ncontent, size_t nlen, EDIT_ITEM *items,
                       size_t n_edits, int has_bom, int had_crlf, TOOLRES *res) {
  BUF out; bg(&out);
  size_t cur = 0;
  for(size_t i = 0; i < n_edits; i++) {
    ba(&out, ncontent + cur, items[i].start - cur);
    ba(&out, items[i].newtext, items[i].newlen);
    cur = items[i].start + items[i].oldlen;
  }
  ba(&out, ncontent + cur, nlen - cur);
  BUF final; bg(&final);
  if(has_bom) ba(&final, "\xEF\xBB\xBF", 3);
  const char *oc = out.p ? out.p : "";
  if(had_crlf) {
    for(size_t i = 0; i < out.n; i++) {
      if(oc[i] == '\n') ba(&final, "\r\n", 2);
      else ba(&final, oc + i, 1);
    }
  } else ba(&final, oc, out.n);
  bfree(&out);
  if(write_file_all(path, final.p ? final.p : "", final.n, 0) != 0) {
    terr(res, "Could not edit file: %s: %s", path, strerror(errno));
  } else {
    BUF msg; bg(&msg);
    bf(&msg, "Successfully replaced %zu block(s) in %s.", n_edits, path);
    tok(res, msg.p);
  }
  bfree(&final);
}

static void tool_edit(json_object *args, TOOLRES *res) {
  const char *path = GS(args, "path");
  if(!path || !*path) { terr(res, "edit: \"path\" is required"); return; }
  json_object *edits = edit_normalize_input(args, res);
  if(!edits) return;
  size_t n_edits = json_object_array_length(edits);
  EDIT_ITEM *items = calloc(n_edits, sizeof *items);
  BUF norm; bg(&norm);
  char *raw = 0;
  int has_bom = 0, had_crlf = 0;
  if(edit_prepare(path, edits, items, n_edits, &norm, &raw, &has_bom, &had_crlf, res) == 0)
    edit_write(path, norm.p ? norm.p : "", norm.n, items, n_edits, has_bom, had_crlf, res);
  bfree(&norm);
  free(raw);
  for(size_t i = 0; i < n_edits; i++) free(items[i].newtext);
  free(items);
  if(edits) json_object_put(edits);
}

/* ------------------------------------------------------------------------- */
/* Ignore rules and directory walking                                        */

typedef struct {
  char *base;   /* relative directory ("" for root) */
  char *pat;
  int neg;
  int dir_only;
  int anchored;
} IGNORE_RULE;
typedef struct {
  IGNORE_RULE *v;
  size_t n, cap;
} IGNORE_STACK;

static int has_upper(const char *s) {
  for(; *s; s++) if(isupper((unsigned char)*s)) return 1;
  return 0;
}
static int smart_icase(const char *pat) { return !has_upper(pat); }

static int glob_match(const char *pat, const char *str, int icase) {
  while(*pat) {
    if(pat[0] == '*' && pat[1] == '*') {
      while(*pat == '*') pat++;
      if(*pat == '/') {
        pat++;
        if(glob_match(pat, str, icase)) return 1;
        for(const char *p = str; *p; p++) {
          if(*p == '/' && glob_match(pat, p + 1, icase)) return 1;
        }
        return 0;
      }
      if(!*pat) return 1;
      for(const char *p = str;; p++) {
        if(glob_match(pat, p, icase)) return 1;
        if(!*p) break;
      }
      return 0;
    } else if(pat[0] == '*') {
      pat++;
      for(const char *p = str;; p++) {
        if(glob_match(pat, p, icase)) return 1;
        if(!*p || *p == '/') break;
      }
      return 0;
    } else if(pat[0] == '?') {
      if(!*str || *str == '/') return 0;
      pat++; str++;
    } else if(pat[0] == '[') {
      if(!*str || *str == '/') return 0;
      const char *p = pat + 1;
      int neg = 0;
      if(*p == '!' || *p == '^') { neg = 1; p++; }
      int matched = 0, first = 1;
      while(*p && (*p != ']' || first)) {
        first = 0;
        unsigned char a = (unsigned char)*p++;
        if(*p == '-' && p[1] && p[1] != ']') {
          p++;
          unsigned char b = (unsigned char)*p++;
          unsigned char c = (unsigned char)*str;
          if(icase) { if(tolower(c) >= tolower(a) && tolower(c) <= tolower(b)) matched = 1; }
          else if(c >= a && c <= b) matched = 1;
        } else {
          if(icase ? tolower((unsigned char)*str) == tolower(a) : (unsigned char)*str == a) matched = 1;
        }
      }
      if(*p == ']') p++;
      if(matched == neg) return 0;
      pat = p; str++;
    } else {
      char a = *pat++, b = *str++;
      if(!b) return 0;
      if(icase ? tolower((unsigned char)a) != tolower((unsigned char)b) : a != b) return 0;
    }
  }
  return *str == 0;
}
static void ignore_load(IGNORE_STACK *st, const char *dir_full, const char *dir_rel) {
  char *gp = path_join(dir_full, ".gitignore");
  size_t len = 0; int e = 0;
  char *data = read_file_all(gp, &len, &e);
  free(gp);
  if(!data) return;
  char *p = data;
  while(p < data + len) {
    char *nl = memchr(p, '\n', (size_t)(data + len - p));
    size_t ll = nl ? (size_t)(nl - p) : (size_t)(data + len - p);
    if(ll && p[ll - 1] == '\r') ll--;
    if(ll > 0 && p[0] != '#') {
      char *line = xstrndup(p, ll);
      char *w = line;
      int neg = 0, dir_only = 0, anchored = 0;
      if(*w == '!') { neg = 1; w++; }
      size_t wl = strlen(w);
      while(wl > 0 && isspace((unsigned char)w[wl - 1])) w[--wl] = 0;
      if(wl > 0 && w[wl - 1] == '/') { dir_only = 1; w[--wl] = 0; }
      if(wl > 0 && w[0] == '/') { anchored = 1; w++; wl--; }
      if(wl > 0) {
        if(st->n == st->cap) { st->cap = st->cap ? st->cap * 2 : 16; st->v = xrealloc(st->v, st->cap * sizeof *st->v); }
        IGNORE_RULE *r = &st->v[st->n++];
        r->base = xstrdup(dir_rel ? dir_rel : "");
        r->pat = xstrdup(w);
        r->neg = neg;
        r->dir_only = dir_only;
        r->anchored = anchored || strchr(w, '/') != 0;
      }
      free(line);
    }
    if(!nl) break;
    p = nl + 1;
  }
  free(data);
}
static void ignore_trim(IGNORE_STACK *st, size_t mark) {
  while(st->n > mark) {
    st->n--;
    free(st->v[st->n].base);
    free(st->v[st->n].pat);
  }
}
static void ignore_free(IGNORE_STACK *st) {
  ignore_trim(st, 0);
  free(st->v);
  st->v = 0; st->cap = 0;
}
static int ignore_match(const IGNORE_STACK *st, const char *rel, int is_dir) {
  int ignored = 0;
  for(size_t i = 0; i < st->n; i++) {
    const IGNORE_RULE *r = &st->v[i];
    if(r->dir_only && !is_dir) continue;
    const char *sub = rel;
    if(r->base && *r->base) {
      size_t bl = strlen(r->base);
      if(strncmp(rel, r->base, bl) != 0) continue;
      if(rel[bl] != '/') continue;
      sub = rel + bl + 1;
    } else if(*rel == '/') sub = rel + 1;
    int m = 0;
    if(r->anchored || strchr(r->pat, '/')) {
      m = glob_match(r->pat, sub, 0);
    } else {
      const char *base = strrchr(sub, '/');
      base = base ? base + 1 : sub;
      m = glob_match(r->pat, base, 0);
    }
    if(m) ignored = r->neg ? 0 : 1;
  }
  return ignored;
}

typedef struct { char *name; int is_dir; int ok; } ENTRY;
static int entry_cmp(const void *a, const void *b) {
  const ENTRY *x = a, *y = b;
  int c = strcasecmp(x->name, y->name);
  return c ? c : strcmp(x->name, y->name);
}
static int list_dir_sorted(const char *path, int follow, ENTRY **out, size_t *count) {
  DIR *d = opendir(path);
  if(!d) return -1;
  ENTRY *v = 0; size_t n = 0, cap = 0;
  struct dirent *de;
  while((de = readdir(d))) {
    if(!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    if(n == cap) { cap = cap ? cap * 2 : 32; v = xrealloc(v, cap * sizeof *v); }
    v[n].name = xstrdup(de->d_name);
    v[n].is_dir = 0;
    v[n].ok = 0;
    n++;
  }
  closedir(d);
  for(size_t i = 0; i < n; i++) {
    char *full = path_join(path, v[i].name);
    struct stat st;
    if((follow ? stat(full, &st) : lstat(full, &st)) == 0) {
      v[i].ok = 1;
      v[i].is_dir = S_ISDIR(st.st_mode);
    }
    free(full);
  }
  if(n > 1) qsort(v, n, sizeof *v, entry_cmp);
  *out = v; *count = n;
  return 0;
}
static void free_entries(ENTRY *v, size_t n) {
  for(size_t i = 0; i < n; i++) free(v[i].name);
  free(v);
}

typedef int (*WALK_CB)(const char *rel, const char *full, int is_dir, void *ud);

static int walk_dir_rec(const char *root_full, const char *rel, IGNORE_STACK *ign, WALK_CB cb, void *ud) {
  char *full = *rel ? path_join(root_full, rel) : xstrdup(root_full);
  size_t mark = ign->n;
  ignore_load(ign, full, rel);
  ENTRY *ents = 0; size_t n = 0;
  if(list_dir_sorted(full, 0, &ents, &n) != 0) {
    free(full);
    ignore_trim(ign, mark);
    return 0;
  }
  int stop = 0;
  for(size_t i = 0; i < n && !stop; i++) {
    if(!strcmp(ents[i].name, ".git")) continue;
    char *crel = *rel ? path_join(rel, ents[i].name) : xstrdup(ents[i].name);
    char *cfull = path_join(full, ents[i].name);
    int is_dir = ents[i].is_dir;
    if(ignore_match(ign, crel, is_dir)) {
      free(crel); free(cfull); continue;
    }
    if(cb(crel, cfull, is_dir, ud)) stop = 1;
    if(!stop && is_dir) {
      if(walk_dir_rec(root_full, crel, ign, cb, ud)) stop = 1;
    }
    free(crel); free(cfull);
  }
  free_entries(ents, n);
  free(full);
  ignore_trim(ign, mark);
  return stop;
}
static int walk_tree(const char *root, WALK_CB cb, void *ud) {
  IGNORE_STACK ign = {0};
  int r = walk_dir_rec(root, "", &ign, cb, ud);
  ignore_free(&ign);
  return r;
}

/* ------------------------------------------------------------------------- */
/* ls / find / grep                                                          */

/* Truncate body to DEFAULT_MAX_BYTES and append the bracketed limit notice. */
static char *finish_head_limited(BUF *body, const char *limit_notice) {
  TRUNC tr;
  truncate_head(body->p ? body->p : "", body->n, INT_MAX, DEFAULT_MAX_BYTES, &tr);
  bfree(body);
  BUF out; bg(&out);
  ba(&out, tr.content, tr.len);
  int any_notice = 0;
  if((limit_notice && *limit_notice) || tr.truncated) {
    ba(&out, "\n\n[", 3);
    if(limit_notice && *limit_notice) {
      bs(&out, limit_notice);
      any_notice = 1;
    }
    if(tr.truncated) {
      if(any_notice) bs(&out, ". ");
      char sz[32]; format_size(DEFAULT_MAX_BYTES, sz, sizeof sz);
      bf(&out, "%s limit reached", sz);
    }
    ba(&out, "]", 1);
  }
  trunc_free(&tr);
  return out.p ? out.p : xstrdup("");
}

static void tool_ls(json_object *args, TOOLRES *res) {
  const char *path = GS(args, "path");
  if(!path || !*path) path = ".";
  int limit = G(args, "limit") ? GN(args, "limit", 500) : 500;
  if(limit < 1) limit = 1;
  if(!path_exists(path)) { terr(res, "Path not found: %s", path); return; }
  if(!path_is_dir(path)) { terr(res, "Not a directory: %s", path); return; }
  ENTRY *v = 0; size_t n = 0;
  if(list_dir_sorted(path, 1, &v, &n) != 0) {
    terr(res, "Cannot read directory: %s: %s", path, strerror(errno));
    return;
  }
  BUF out; bg(&out);
  int shown = 0;
  int entry_limit_reached = 0;
  for(size_t i = 0; i < n; i++) {
    if(shown >= limit) { entry_limit_reached = 1; break; }
    if(!v[i].ok) continue;
    if(shown > 0) ba(&out, "\n", 1);
    bs(&out, v[i].name);
    if(v[i].is_dir) ba(&out, "/", 1);
    shown++;
  }
  free_entries(v, n);
  if(shown == 0) {
    bfree(&out);
    tok(res, xstrdup("(empty directory)"));
    return;
  }
  char notice[128] = "";
  if(entry_limit_reached)
    snprintf(notice, sizeof notice, "%d entries limit reached. Use limit=%d for more", limit, limit * 2);
  tok(res, finish_head_limited(&out, notice));
}

typedef struct {
  const char *pattern;
  char **matches;
  size_t n, cap;
  size_t max_keep;
} FIND_CTX;
static int find_cb(const char *rel, const char *full, int is_dir, void *ud) {
  (void)full;
  FIND_CTX *c = ud;
  int icase = smart_icase(c->pattern);
  int m;
  if(strchr(c->pattern, '/')) {
    const char *p = c->pattern;
    while(p[0] == '.' && p[1] == '/') p += 2;
    m = glob_match(p, rel, icase);
  } else {
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    m = glob_match(c->pattern, base, icase);
  }
  (void)is_dir;
  if(m) {
    if(c->n < c->max_keep) {
      if(c->n == c->cap) { c->cap = c->cap ? c->cap * 2 : 128; c->matches = xrealloc(c->matches, c->cap * sizeof *c->matches); }
      c->matches[c->n++] = xstrdup(rel);
    }
    if(c->n >= c->max_keep) return 1;
  }
  return 0;
}
static int str_cmp(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}
static void do_find(json_object *args, TOOLRES *res) {
  const char *pattern = GS(args, "pattern");
  if(!pattern || !*pattern) { terr(res, "find: \"pattern\" is required"); return; }
  const char *path = GS(args, "path");
  if(!path || !*path) path = ".";
  int limit = G(args, "limit") ? GN(args, "limit", 1000) : 1000;
  if(limit < 1) limit = 1;
  if(!path_exists(path)) { terr(res, "Path not found: %s", path); return; }
  if(!path_is_dir(path)) { terr(res, "Not a directory: %s", path); return; }
  FIND_CTX c = {0};
  c.pattern = pattern;
  c.max_keep = (size_t)limit + 1; /* one past limit proves truncation */
  walk_tree(path, find_cb, &c);
  int limit_reached = c.n > (size_t)limit;
  size_t n = c.n > (size_t)limit ? (size_t)limit : c.n;
  if(n > 1) qsort(c.matches, n, sizeof *c.matches, str_cmp);
  if(n == 0) {
    for(size_t i = 0; i < c.n; i++) free(c.matches[i]);
    free(c.matches);
    tok(res, xstrdup("No files found matching pattern"));
    return;
  }
  BUF out; bg(&out);
  for(size_t i = 0; i < n; i++) {
    if(i > 0) ba(&out, "\n", 1);
    bs(&out, c.matches[i]);
  }
  char notice[64] = "";
  if(limit_reached) snprintf(notice, sizeof notice, "%d results limit reached", limit);
  char *text = finish_head_limited(&out, notice);
  for(size_t i = 0; i < c.n; i++) free(c.matches[i]);
  free(c.matches);
  tok(res, text);
}

typedef struct {
  regex_t re;
  const char *glob;
  int is_dir_search;
  int context;
  int limit;
  int matches;
  int more_matches;
  int line_truncated;
  BUF out;
  int lines_written;
} GREP_CTX;

static void grep_push_line(GREP_CTX *g, const char *display, int lineno, const char *line, int is_match) {
  int was_trunc = 0;
  char *tr = truncate_line(line, GREP_MAX_LINE_LENGTH, &was_trunc);
  if(was_trunc) g->line_truncated = 1;
  if(g->lines_written > 0) ba(&g->out, "\n", 1);
  if(is_match) bf(&g->out, "%s:%d: %s", display, lineno, tr);
  else bf(&g->out, "%s-%d- %s", display, lineno, tr);
  g->lines_written++;
  free(tr);
}

static int grep_filter_glob(const char *glob, const char *rel) {
  if(!glob || !*glob) return 1;
  const char *p = glob;
  while(p[0] == '.' && p[1] == '/') p += 2;
  int icase = smart_icase(p);
  if(strchr(p, '/')) return glob_match(p, rel, icase);
  const char *base = strrchr(rel, '/');
  base = base ? base + 1 : rel;
  return glob_match(p, base, icase);
}

static void grep_file(GREP_CTX *g, const char *full, const char *rel) {
  if(!grep_filter_glob(g->glob, rel)) return;
  size_t len = 0; int e = 0;
  char *data = read_file_all(full, &len, &e);
  if(!data) return;
  /* Skip binary files, like ripgrep. */
  if(memchr(data, 0, len)) { free(data); return; }
  char *display;
  if(g->is_dir_search) display = xstrdup(rel);
  else display = path_basename(rel);
  /* Split into lines in place. */
  typedef struct { char *s; int no; } LINE;
  LINE *lines = 0; size_t nlines = 0, cap = 0;
  char *p = data;
  char *end = data + len;
  int lineno = 0;
  while(p < end) {
    lineno++;
    char *nl = memchr(p, '\n', (size_t)(end - p));
    size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
    char *s = p;
    if(ll && s[ll - 1] == '\r') s[ll - 1] = 0;
    if(nl) *nl = 0;
    if(nlines == cap) { cap = cap ? cap * 2 : 64; lines = xrealloc(lines, cap * sizeof *lines); }
    lines[nlines].s = s; lines[nlines].no = lineno;
    nlines++;
    if(!nl) break;
    p = nl + 1;
    if(p == end) break; /* trailing newline: no extra empty line */
  }
  int after = 0;
  int last_printed = -1;
  for(size_t i = 0; i < nlines; i++) {
    int is_match = regexec(&g->re, lines[i].s, 0, 0, 0) == 0;
    if(is_match && g->matches >= g->limit) {
      g->more_matches = 1;
      break;
    }
    if(is_match) {
      g->matches++;
      if(g->context > 0) {
        int from = (int)i - g->context;
        if(from < 0) from = 0;
        for(int j = from; j < (int)i; j++) {
          if(j <= last_printed) continue;
          grep_push_line(g, display, lines[j].no, lines[j].s, 0);
          last_printed = j;
        }
      }
      if((int)i > last_printed) grep_push_line(g, display, lines[i].no, lines[i].s, 1);
      last_printed = (int)i;
      after = g->context;
    } else if(after > 0) {
      if((int)i > last_printed) {
        grep_push_line(g, display, lines[i].no, lines[i].s, 0);
        last_printed = (int)i;
      }
      after--;
    }
  }
  free(lines);
  free(display);
  free(data);
}
static int grep_cb(const char *rel, const char *full, int is_dir, void *ud) {
  GREP_CTX *g = ud;
  if(is_dir) return 0;
  grep_file(g, full, rel);
  if(g->more_matches) return 1;
  return 0;
}
static void tool_grep(json_object *args, TOOLRES *res) {
  const char *pattern = GS(args, "pattern");
  if(!pattern || !*pattern) { terr(res, "grep: \"pattern\" is required"); return; }
  const char *path = GS(args, "path");
  if(!path || !*path) path = ".";
  const char *glob = GS(args, "glob");
  int ignore_case = GB(args, "ignoreCase", 0);
  int literal = GB(args, "literal", 0);
  int context = G(args, "context") ? GN(args, "context", 0) : 0;
  if(context < 0) context = 0;
  int limit = G(args, "limit") ? GN(args, "limit", 100) : 100;
  if(limit < 1) limit = 1;
  if(!path_exists(path)) { terr(res, "Path not found: %s", path); return; }
  /* Compile pattern (escape if literal). */
  BUF pat; bg(&pat);
  if(literal) {
    for(const char *p = pattern; *p; p++) {
      if(strchr(".^$*+?()[]{}|\\", *p)) ba(&pat, "\\", 1);
      ba(&pat, p, 1);
    }
  } else bs(&pat, pattern);
  GREP_CTX g = {0};
  g.glob = glob;
  g.context = context;
  g.limit = limit;
  int flags = REG_EXTENDED | (ignore_case ? REG_ICASE : 0);
  int rc = regcomp(&g.re, pat.p ? pat.p : "", flags);
  if(rc != 0) {
    char eb[256]; regerror(rc, &g.re, eb, sizeof eb);
    bfree(&pat);
    terr(res, "Invalid regex: %s", eb);
    return;
  }
  bfree(&pat);
  g.is_dir_search = path_is_dir(path);
  if(g.is_dir_search) {
    walk_tree(path, grep_cb, &g);
  } else {
    char *base = path_basename(path);
    grep_file(&g, path, base);
    free(base);
  }
  regfree(&g.re);
  if(g.matches == 0) {
    bfree(&g.out);
    tok(res, xstrdup("No matches found"));
    return;
  }
  char notice[128] = "";
  if(g.more_matches)
    snprintf(notice, sizeof notice, "%d matches limit reached. Use limit=%d for more", limit, limit * 2);
  tok(res, finish_head_limited(&g.out, notice));
}

/* ------------------------------------------------------------------------- */
/* bash tool                                                                 */

static void bash_format_output(const char *raw, size_t raw_len, int *exit_code,
                               SHELL_OUTCOME outcome, double timeout_secs,
                               double wall, TOOLRES *res) {
  const char *status = 0;
  char status_buf[256];
  if(outcome == SHELL_TIMED_OUT) { snprintf(status_buf, sizeof status_buf, "Command timed out after %g seconds", timeout_secs); status = status_buf; }
  else if(outcome == SHELL_INTERRUPTED) status = "Command interrupted";
  else if(outcome == SHELL_TOO_LARGE) status = "Command output exceeded the size limit and was stopped";
  else if(*exit_code != 0) { snprintf(status_buf, sizeof status_buf, "Command exited with code %d", *exit_code); status = status_buf; }

  TRUNC tr;
  truncate_tail(raw, raw_len, DEFAULT_MAX_LINES, DEFAULT_MAX_BYTES, &tr);
  char *saved_path = 0, *save_err = 0;
  if(tr.truncated) {
    saved_path = save_temp_file("soloua-bash", ".log", raw, raw_len, &save_err);
  }
  BUF text; bg(&text);
  if(tr.truncated) {
    ba(&text, tr.content, tr.len);
    add_gap(&text);
    if(tr.last_line_partial) {
      bf(&text, "[Showing last %zu bytes of line %d. ", tr.output_bytes, tr.total_lines);
    } else if(tr.by_lines) {
      bf(&text, "[Showing lines %d-%d of %d. ", tr.start_line, tr.total_lines, tr.total_lines);
    } else {
      char sz[32]; format_size(DEFAULT_MAX_BYTES, sz, sizeof sz);
      bf(&text, "[Showing lines %d-%d of %d (%s limit). ", tr.start_line, tr.total_lines, tr.total_lines, sz);
    }
    if(saved_path) bf(&text, "Full output: %s]", saved_path);
    else bf(&text, "Could not save the full output: %s]", save_err ? save_err : "unknown error");
  } else if(raw_len > 0) {
    ba(&text, raw, raw_len);
  } else if(!status) {
    bs(&text, "(no output)");
  } else if(outcome == SHELL_OK) {
    bs(&text, "(no output)");
  }
  if(status) {
    add_gap(&text);
    bs(&text, status);
  }
  if(outcome == SHELL_TIMED_OUT || outcome == SHELL_INTERRUPTED || outcome == SHELL_TOO_LARGE) {
    /* pi throws on timeout/interruption, so codemode sees an error and no structured value. */
    res->is_error = 1;
    res->text = text.p ? text.p : xstrdup("");
    res->structured = 0;
    trunc_free(&tr);
    free(saved_path); free(save_err);
    return;
  }
  /* Structured output: up to 1 MiB, keeping head and tail around an omission marker. */
  json_object *so = json_object_new_object();
  char *outbuf = 0;
  int full_truncated = 0;
  if(raw_len <= STRUCTURED_OUTPUT_MAX_BYTES) {
    outbuf = xstrndup(raw, raw_len);
  } else {
    full_truncated = 1;
    size_t half = STRUCTURED_OUTPUT_MAX_BYTES / 2;
    size_t omitted = raw_len - half * 2;
    BUF ob; bg(&ob);
    ba(&ob, raw, half);
    bf(&ob, "\n\n[... %zu bytes omitted ...]\n\n", omitted);
    ba(&ob, raw + raw_len - half, half);
    outbuf = ob.p;
  }
  A(so, "output", S(outbuf ? outbuf : ""));
  A(so, "truncated", B(full_truncated));
  if(full_truncated) {
    if(saved_path) A(so, "full_output_path", S(saved_path));
    else A(so, "full_output_error", S(save_err ? save_err : "unknown error"));
  }
  A(so, "exit_code", N(*exit_code));
  A(so, "wall_time_seconds", D(round(wall * 10.0) / 10.0));
  res->structured = so;
  res->text = text.p ? text.p : xstrdup("");
  res->is_error = *exit_code != 0;
  free(outbuf);
  trunc_free(&tr);
  free(saved_path); free(save_err);
}

static void tool_bash(json_object *args, TOOLRES *res, double deadline) {
  const char *cmd = GS(args, "command");
  if(!cmd) { terr(res, "bash: \"command\" is required"); return; }
  const char *q = cmd;
  while(*q && isspace((unsigned char)*q)) q++;
  if(!*q) { terr(res, "bash: \"command\" must not be blank"); return; }
  double timeout_secs = TO > 0 ? (double)TO : 0;
  if(G(args, "timeout")) {
    if(!is_json_number(G(args, "timeout"))) {
      terr(res, "bash: timeout must be a number of seconds"); return;
    }
    timeout_secs = GD(args, "timeout", 0);
    if(!(timeout_secs > 0)) { terr(res, "Invalid timeout: must be a positive number of seconds"); return; }
  }
  if(deadline > 0) {
    double rem = deadline - now_mono();
    if(rem <= 0) {
      terr(res, "Command timed out after %g seconds", timeout_secs);
      return;
    }
    if(timeout_secs <= 0 || rem < timeout_secs) timeout_secs = rem;
  }
  char *out = 0; int rc = 1; SHELL_OUTCOME outcome = SHELL_OK; double wall = 0;
  tool_run_shell(cmd, timeout_secs, &out, &rc, &outcome, &wall);
  size_t olen = out ? strlen(out) : 0;
  bash_format_output(out ? out : "", olen, &rc, outcome, timeout_secs, wall, res);
  free(out);
}

/* ------------------------------------------------------------------------- */
/* define_tool                                                               */

static int valid_tool_name(const char *s) {
  if(!s || !*s || strlen(s) > 64) return 0;
  unsigned char c0 = (unsigned char)s[0];
  if(!(isalpha(c0) || c0 == '_')) return 0;
  for(const char *p = s + 1; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if(!(isalnum(c) || c == '_')) return 0;
  }
  return 1;
}

static int normalized_eq(const char *norm, const char *name) {
  if(!name) return 0;
  char n[128];
  normalize_name(name, n, sizeof n);
  return !strcmp(norm, n);
}

static void tool_define_tool(json_object *args, TOOLRES *res) {
  const char *name = GS(args, "name");
  const char *desc = GS(args, "description");
  const char *code = GS(args, "code");
  json_object *sv = G(args, "scope");
  if(sv && json_object_get_type(sv) != json_type_string) {
    terr(res, "define_tool: \"scope\" must be \"project\" or \"global\"");
    return;
  }
  const char *scope = custom_scope(sv ? json_object_get_string(sv) : 0);
  if(!scope) {
    terr(res, "define_tool: \"scope\" must be \"project\" or \"global\"");
    return;
  }
  if(!name || !*name) { terr(res, "define_tool: \"name\" is required"); return; }
  if(!valid_tool_name(name)) {
    terr(res, "define_tool: name must be 1-64 chars: letters, digits, underscores; start with a letter or underscore");
    return;
  }
  if(!desc || !*desc) { terr(res, "define_tool: \"description\" is required"); return; }
  if(!code) { terr(res, "define_tool: \"code\" is required"); return; }
  int nonblank = 0;
  for(const char *p = code; *p; p++) if(!isspace((unsigned char)*p)) { nonblank = 1; break; }
  if(!nonblank) { terr(res, "define_tool: \"code\" must not be blank"); return; }
  char norm[128];
  normalize_name(name, norm, sizeof norm);
  json_object *arr = tool_custom_array(1);
  const char *conflict = 0;
  int ck = custom_name_conflicts(name, norm, &conflict);
  if(ck == 1) {
    terr(res, "define_tool: \"%s\" conflicts with built-in tool \"%s\"", name, conflict);
    return;
  }
  if(ck == 2) {
    terr(res, "define_tool: \"%s\" conflicts with MCP tool \"%s\"", name, conflict);
    return;
  }
  if(ck == 3) {
    terr(res, "define_tool: \"%s\" conflicts with existing tool \"%s\"", name, conflict);
    return;
  }
  int perr = 0;
  json_object *params = custom_params_owned(G(args, "parameters"), &perr);
  if(!params) {
    if(perr == 1) terr(res, "define_tool: \"parameters\" must be a JSON Schema object");
    else terr(res, "define_tool: parameters schema must have type \"object\"");
    return;
  }
  int updated = custom_arr_find_named(arr, name) != 0;
  char *target = custom_store_path(scope);
  if(!target) {
    json_object_put(params);
    terr(res, "define_tool: no tools.json path for %s scope", scope);
    return;
  }
  char *gerr = 0;
  int saved = custom_save_def(target, name, desc, params, code, &gerr);
  json_object_put(params);
  if(!saved) {
    terr(res, "define_tool: %s", gerr ? gerr : "cannot save tool");
    free(gerr);
    free(target);
    return;
  }
  tool_custom_load_layers();
  session_tools_changed();
  BUF msg; bg(&msg);
  int n = tool_custom_count();
  bf(&msg, "%s custom tool \"%s\" (%d custom tool%s available, %s scope: %s).",
     updated ? "Updated" : "Defined", name, n, n == 1 ? "" : "s", scope, target);
  json_object *active = tool_custom_find(name);
  const char *ac = active ? GS(active, "code") : 0;
  const char *ad = active ? GS(active, "description") : 0;
  if(!ac || strcmp(ac, code) || !ad || strcmp(ad, desc))
    bf(&msg, " Note: a same-named tool from another scope shadows this definition here.");
  free(gerr);
  free(target);
  res->text = msg.p ? msg.p : xstrdup("");
  res->is_error = 0;
}

/* ------------------------------------------------------------------------- */
/* Dispatch                                                                  */

int tool_execute(const char *name, json_object *args, TOOLRES *res, int nested, double deadline) {
  memset(res, 0, sizeof *res);
  if(!name || !*name) { terr(res, "tool call has no name"); return 0; }
  TOOL_ENTRY entry;
  if(!tool_catalog_find(name, &entry)) { terr(res, "Unknown tool: %s", name); return 0; }
  if(nested && !strcmp(name, "codemode")) {
    terr(res, "Scripts cannot call codemode; use the other tools directly.");
    return 0;
  }
  if(nested && !strcmp(name, "subagent")) {
    terr(res, "Scripts cannot call subagent; call it directly.");
    return 0;
  }
  if(!tool_allowed(name)) {
    terr(res, "%s is not available in this subagent's tool list", name);
    return 0;
  }
  if(args && json_object_get_type(args) != json_type_object) {
    terr(res, "%s: tool arguments must be a JSON object", name);
    return 0;
  }
  if(!args) args = json_object_new_object();
  else json_object_get(args);
  res->dispatched = 1;
  char *deny = 0;
  if(plugin_pre_tool_hook(name, args, nested, deadline, &deny)) {
    res->is_error = 1;
    res->text = deny ? deny : xstrdup("Tool call denied by plugin");
    json_object_put(args);
    return res->dispatched;
  }
  if(entry.source == TOOL_SRC_BUILTIN) {
    if(!strcmp(name, "read")) tool_read(args, res);
    else if(!strcmp(name, "write")) tool_write(args, res);
    else if(!strcmp(name, "edit")) tool_edit(args, res);
    else if(!strcmp(name, "bash")) tool_bash(args, res, deadline);
    else if(!strcmp(name, "grep")) tool_grep(args, res);
    else if(!strcmp(name, "find")) do_find(args, res);
    else if(!strcmp(name, "ls")) tool_ls(args, res);
    else if(!strcmp(name, "define_tool")) tool_define_tool(args, res);
    else if(!strcmp(name, "codemode")) run_codemode_tool(args, res);
    else if(!strcmp(name, "subagent")) run_subagent_tool(args, res, deadline);
    else if(!strcmp(name, "recall")) {
      if(!tuck_has_compaction()) terr(res, "No compacted history; recall is only available after context compaction.");
      else tuck_recall_tool(args, res);
    }
  } else if(entry.source == TOOL_SRC_CUSTOM) {
    run_custom_tool(entry.custom, args, res, deadline);
  } else {
    mcp_call_tool(name, args, res);
  }
  plugin_post_tool_hook(name, args, nested, res, deadline);
  json_object_put(args);
  return res->dispatched;
}
