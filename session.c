/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: session persistence, system prompt, resume, list and export.
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Session                                                                   */

static int session_has_conversation(json_object *o) {
  json_object *ms = o ? G(o, "messages") : 0;
  if(!ms || json_object_get_type(ms) != json_type_array) return 0;
  for(size_t i = 0; i < json_object_array_length(ms); i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    if(role && (!strcmp(role, "user") || !strcmp(role, "assistant"))) return 1;
  }
  return 0;
}

/* Transcripts hold whatever the user pasted, so session files are private to
   the user and written through a temp file (never a truncated session). */
#define SESSION_FILE_MODE 0600
#define SESSION_DIR_MODE 0700

static int session_write(const char *path, const char *data, size_t len) {
  return write_file_atomic(path, data, len, 1, SESSION_FILE_MODE);
}

static void session_save_failed(const char *path, int err) {
  char msg[512];
  snprintf(msg, sizeof msg, "session save failed: %s: %s", path ? path : "?", strerror(err));
  json_object *o = ev_new("notice");
  A(o, "text", S(msg));
  eng_emit(o);
}

/* A session id names a file in .soloua_sessions and travels in a provider
   header, so only plain identifier characters are acceptable. */
static int valid_session_id(const char *id) {
  if(!id || !*id || strlen(id) > 96) return 0;
  for(const char *p = id; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if(!(isalnum(c) || c == '-' || c == '_')) return 0;
  }
  return 1;
}

static void session_save_file(const char *dir, const char *sid, const char *j) {
  if(!dir || !*dir || !valid_session_id(sid)) return;
  char *mp = malloc(strlen(dir) + strlen(sid) + 8);
  if(!mp) return;
  sprintf(mp, "%s/%s.json", dir, sid);
  mkdir_p(dir);
  chmod(dir, SESSION_DIR_MODE);
  if(session_write(mp, j, strlen(j)) != 0) session_save_failed(mp, errno);
  free(mp);
}

void session_save(void) {
  const char *j, *sid;
  if(!SSN || !SF) return;
  j = json_object_to_json_string_ext(SSN, JSON_C_TO_STRING_PRETTY);
  if(!j) return;
  sid = GS(SSN, "session_id");
  if(SOLOUA_CUR && SOLOUA_CUR->session_pinned) {
    /* Pinned sessions only ever live in .soloua_sessions/<id>.json. */
    session_save_file(SDIR, sid, j);
    return;
  }
  if(session_write(SF, j, strlen(j)) != 0) session_save_failed(SF, errno);
  if(session_has_conversation(SSN)) session_save_file(SDIR, sid, j);
}

static json_object *read_json_object_file(const char *path) {
  if(!path) return 0;
  size_t len = 0;
  int err = 0;
  char *b = read_file_all(path, &len, &err);
  if(!b) return 0;
  json_object *o = json_tokener_parse(b);
  free(b);
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    return 0;
  }
  return o;
}

static int session_load_file(const char *path) {
  json_object *o = read_json_object_file(path);
  if(!o) return 0;
  json_object *m = G(o, "messages");
  if(!m || json_object_get_type(m) != json_type_array) {
    json_object_put(o);
    return 0;
  }
  if(SSN) json_object_put(SSN);
  SOLOUA_CUR->ssn = o;
  /* Custom tools live only in tools.json layers; drop legacy session copies. */
  json_object_object_del(SSN, "custom_tools");
  return 1;
}

void session_load(void) { session_load_file(SF); }

static void append_limited_file(BUF *b, const char *path, const char *pre, const char *post, size_t *budget) {
  if(!b || !path || !budget || !*budget) return;
  size_t len = 0;
  int err = 0;
  char *data = read_file_all(path, &len, &err);
  if(!data) return;
  size_t take = len > 32768 ? 32768 : len;
  if(take > *budget) take = *budget;
  bf(b, "%s%s%s\n", pre, path, post);
  ba(b, data, take);
  if(take && data[take - 1] != '\n') ba(b, "\n", 1);
  if(take < len) ba(b, "[truncated]\n", 12);
  *budget -= take;
  free(data);
}

static void append_agents_file(BUF *b, const char *dir, size_t *budget) {
  if(!b || !dir || !budget || !*budget) return;
  char *path = path_join(dir, "AGENTS.md");
  if(!path_exists(path)) {
    free(path);
    path = path_join(dir, "CLAUDE.md");
  }
  append_limited_file(b, path, "\n### ", "", budget);
  free(path);
}

static void append_context_block(BUF *b) {
  char cwd[4096] = "", os[256] = "unknown", date[64] = "";
  const char *shell = SH[0] ? SH : "bash";
  snprintf(cwd, sizeof cwd, "%s", SOLOUA_CUR->workspace ? SOLOUA_CUR->workspace : ".");
  struct utsname un;
  if(!uname(&un)) snprintf(os, sizeof os, "%s %s (%s)", un.sysname, un.release, un.machine);
  time_t t = time(0);
  struct tm tmv;
  if(localtime_r(&t, &tmv)) strftime(date, sizeof date, "%Y-%m-%d", &tmv);
  char *root = find_git_root(cwd);
  bf(b, "\n## Environment\n- cwd: %s\n- OS: %s\n- shell: %s\n- date: %s\n- git root: %s\n",
     cwd, os, shell, date, root ? root : "none");

  size_t budget = 65536;
  char *gp = config_path("AGENTS.md");
  if(gp) {
    append_limited_file(b, gp, "\n## Global instructions (", ")", &budget);
    free(gp);
  }
  BUF ab; bg(&ab);
  if(root && !strncmp(cwd, root, strlen(root))) {
    const char *rel = cwd + strlen(root);
    while(*rel == '/') rel++;
    char *cur = xstrdup(root);
    append_agents_file(&ab, cur, &budget);
    const char *p = rel;
    while(*p) {
      const char *slash = strchr(p, '/');
      size_t n = slash ? (size_t)(slash - p) : strlen(p);
      char *comp = xstrndup(p, n);
      char *next = path_join(cur, comp);
      free(comp);
      free(cur);
      cur = next;
      append_agents_file(&ab, cur, &budget);
      if(!slash) break;
      p = slash + 1;
    }
    free(cur);
  } else {
    append_agents_file(&ab, cwd, &budget);
  }
  if(ab.n) {
    bs(b, "\n## Project instructions\n");
    ba(b, ab.p, ab.n);
  }
  bfree(&ab);
  free(root);
}

static char *build_system_prompt(void) {
  if(SYS && *SYS) return xstrdup(SYS);
  BUF b; bg(&b);
  bf(&b,
    "You are Soloua, a minimal but capable coding agent. Solve the user's task with the tools provided: "
    "read, write, edit, bash, grep, find, ls, define_tool, codemode, plus any custom tools you define.\n"
    "Work fast. Never fabricate results: report only what your tools actually returned. Inspect, build and verify concretely. "
    "On failure read the error and retry with a fix; never repeat the same failing action. Avoid context overflow: check file length before reading, and filter large outputs inside codemode. "
    "Stop when the goal is met; report results, not process.\n"
    "If the conversation was compacted, use the recall tool with a query or #index to read original messages and tool outputs.\n"
    "Prefer read/write/edit/grep/find/ls over shell equivalents for file work; use bash for commands, builds and tests.\n"
    "To inspect or configure Soloua itself, use `soloua -C schema` (keys, environment variables, defaults), "
    "`soloua -C show` (effective values and sources), `soloua -C path`, `soloua -C init`, or `/config` in the REPL; "
    "config-file edits apply on restart, while REPL commands such as /model apply immediately. "
    "Startup always begins a fresh session; use `/resume` or `soloua -r -p ...` to restore an old/current session explicitly.\n"
    "Use define_tool to grow your toolkit: turn a repeatable workflow into a custom LuaJIT tool. scope \"project\" (default) saves it in .soloua/tools.json at the git root (or cwd outside git); use scope \"global\" for reusable cross-project capabilities such as web search, saved in the user tools.json in the config dir. A tool becomes a normal tool in your tool list and in codemode's `tools.*`. Custom tools receive their arguments in global `args` and can call `tools.*`, `text()`, `return`, `print`/`console.*`, `api()`; they cannot call codemode or use store/load.\n"
    "Use codemode (LuaJIT) to batch tool calls, chain them, or filter large output instead of many separate tool calls. "
    "Scripts call `tools.<name>(args)` with one Lua table per call, synchronously, and only what they emit with `text()`, `return`, or `print`/`console.*` reaches you. "
    "`return api(\"...\")` shows tool declarations; `tools.bash(args)` resolves to a table with `output`, `truncated`, `full_output_path?`, `full_output_error?`, `exit_code`, `wall_time_seconds`, while the other tools resolve to text strings.\n"
    "Use subagent to delegate a self-contained side task: it runs a fresh agent turn in its own context and pinned session, with its own model and tool scope, streams its progress as nested events, and returns only its final reply plus its `session: <id>` line. Pass that id back as `session` to keep iterating in the same subagent; a strong model can plan while a cheaper model does the grunt work. For independent tasks that can run at once, start subagents with `background: true`, then block on `wait` (\"any\" or one id) and follow up or dispatch more while the rest run.\n"
    "Use `%s` (create it if missing) for all scratch files: logs, downloads, temp builds. "
    "Put permanent artifacts in the current working directory unless told otherwise. Write files with the write tool, not shell redirection, unless you need shell features.\n"
    "When writing code: two-space indent, no tabs (Makefiles excepted); no space between a keyword and `(` in C-like languages; fewest third-party dependencies; always test; no emojis; respect AGENTS.md.\n"
    "Reply in concise, human-formatted plain text, not Markdown.\n"
    "\n## Tool selection\n"
    "Pick the cheapest tool that finishes the job: direct tool < bash < codemode < subagent, in overhead and tokens. "
    "One lookup or edit: the direct tool (read/grep/find/ls/edit/write). One command, build, test or git step: one bash call. Do not wrap a single call in codemode or spawn a subagent for it.\n"
    "Use codemode when the work is scriptable or loud: two or more related calls whose arguments depend on earlier results, a loop over files, or output too large to read raw (filter, count, aggregate in the script and emit only the short result). Do not use it for one command a bash pipeline already handles. Calls inside a script run serially in a forked Lua worker; side effects are real and never rolled back.\n"
    "Use subagent for work that is self-contained, substantial and would flood or bias this context: broad exploration, independent review or verification in a fresh context, mechanical work on a cheaper model with a narrowed `tools` list, or a side workstream resumed by `session`. Write a complete brief (it sees none of this conversation) and state exactly what to return. Skip it for small work, results you need immediately, tightly coupled implementation, and concurrent edits to files you are editing yourself (the workspace is shared).\n"
    "\n## codemode\n"
    "Write Lua 5.1 (LuaJIT) code, not Python, JavaScript, or Lua 5.2+/5.3/5.4. "
    "Lua 5.1 rules: use `bit.band/bor/bxor/bnot/lshift/rshift` (no `& | ~ << >>` operators); `/` only (no `//`); global `unpack(t, i, j)` (no `table.unpack`); no `goto`, `table.move`, `math.type`, `utf8`, or `string.pack`; tables are 1-based (`#t`, `ipairs`, `t[1]`); `nil`/`true`/`false` (not `None`/`True`/`False`/`null`); concat with `..` (not `+`); inequality is `~=` (not `!=`); call methods with `:` and format with `string.format`.\n"
    "LuaJIT scripts can call every tool in your tool list except `codemode` through `tools.<name>(args)` (including `define_tool` and custom tools).\n"
    "Globals: `text(value)`, `print(...)`, `console.log/info/warn/error/debug(...)`, `exit()`, `store(key, value)`/`load(key)` across calls, `api(...)`, `ALL_TOOLS`, `searchTools(query, opts)`, `describeTool(name)`, `describeNamespace(name)`.\n"
    "Optional first line: `-- @options: {\"max_output_tokens\": 10000, \"timeout_ms\": 60000}`. The timeout is a hard deadline enforced by killing the forked LuaJIT worker; omit it for no deadline (Ctrl-C still interrupts). The sandbox has no io, os, package, require, debug, ffi or jit.",
    TMP ? TMP : "/tmp/soloua");
  append_context_block(&b);
  if(NSKILL) {
    bs(&b, "\n## Skills\nAvailable skills (read SKILL.md with the read tool when a task matches; only load one when needed; invoke directly with /<name>):\n");
    for(int i = 0; i < NSKILL; i++)
      bf(&b, "- %s: %s (%s)\n", SKILLS[i].name, SKILLS[i].desc, SKILLS[i].path);
  }
  if(mcp_tool_count() > 0)
    bf(&b, "\n## MCP tools\n%d external MCP tool(s) are available as mcp__<server>__<tool> in your tool list and via codemode tools.*.\n",
       mcp_tool_count());
  if(SOLOUA_CUR && SOLOUA_CUR->subagent_depth > 0) {
    bs(&b, "\n## Subagent\nYou are a subagent: complete the task in the latest user message and reply with the result. Do not ask questions; make reasonable choices and report them.\n");
    if(SOLOUA_CUR->tool_allow) {
      bs(&b, "Tool restriction: only these tools are callable in this run: ");
      for(int i = 0; i < SOLOUA_CUR->ntool_allow; i++) {
        if(i) bs(&b, ", ");
        bs(&b, SOLOUA_CUR->tool_allow[i]);
      }
      bs(&b, ". Ignore instructions about other tools.\n");
    }
  }
  return b.p ? b.p : xstrdup("You are Soloua.");
}

static json_object *make_system_message(void) {
  char *sp = build_system_prompt();
  json_object *sy = json_object_new_object();
  A(sy, "role", S("system"));
  A(sy, "content", S(sp));
  free(sp);
  return sy;
}

static void gen_session_id(char *out, size_t n) {
  unsigned char b[16];
  size_t got = 0;
  FILE *f = fopen("/dev/urandom", "rb");
  if(f) {
    got = fread(b, 1, sizeof b, f);
    fclose(f);
  }
  if(got != sizeof b) {
    unsigned long long seed = (unsigned long long)time(0) ^ ((unsigned long long)getpid() << 16);
    for(size_t i = 0; i < sizeof b; i++) {
      seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
      b[i] = (unsigned char)(seed >> 33);
    }
  }
  b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
  b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
  snprintf(out, n,
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
           b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

void ensure_session_id(int force) {
  if(!SSN) return;
  const char *cur = GS(SSN, "session_id");
  if(!force && cur && *cur && valid_session_id(cur)) return;
  char id[37];
  gen_session_id(id, sizeof id);
  A(SSN, "session_id", S(id));
}

void create_session(void) {
  json_object *ms;
  if(SSN) json_object_put(SSN);
  SOLOUA_CUR->ssn = json_object_new_object();
  A(SSN, "model", S(MOD));
  A(SSN, "reasoning_effort", S(RSN));
  A(SSN, "temperature", D(TEMP));
  A(SSN, "stream", B(STREAM));
  A(SSN, "tool_choice", S("auto"));
  A(SSN, "tools", tool_build_schema());
  A(SSN, "codemode_store", json_object_new_object());
  ensure_session_id(1);
  ms = json_object_new_array();
  json_object_array_add(ms, make_system_message());
  A(SSN, "messages", ms);
}

/* Pre-creates the pinned session file for a background subagent so the
   parent owns the job handle (the session id) before the child starts. The
   child attaches it like any other session and fills in messages and tools. */
int session_create_child(const char *parent_id, const char *model, char *id_out, size_t n) {
  if(!SDIR || !*SDIR || !id_out || n < 37) return 1;
  char id[37];
  gen_session_id(id, sizeof id);
  json_object *o = json_object_new_object();
  A(o, "model", S(model && *model ? model : (MOD ? MOD : "")));
  A(o, "reasoning_effort", S(RSN ? RSN : ""));
  A(o, "temperature", D(TEMP));
  A(o, "stream", B(STREAM));
  A(o, "tool_choice", S("auto"));
  A(o, "tools", tool_build_schema());
  A(o, "codemode_store", json_object_new_object());
  A(o, "session_id", S(id));
  if(parent_id && *parent_id) A(o, "parent_session", S(parent_id));
  A(o, "messages", json_object_new_array());
  const char *j = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PRETTY);
  BUF p; bg(&p);
  bf(&p, "%s/%s.json", SDIR, id);
  mkdir_p(SDIR);
  chmod(SDIR, SESSION_DIR_MODE);
  int rc = j ? session_write(p.p, j, strlen(j)) : -1;
  bfree(&p);
  json_object_put(o);
  if(rc != 0) return 1;
  snprintf(id_out, n, "%s", id);
  return 0;
}

void refresh_system_message(void) {
  json_object *ms = G(SSN, "messages");
  if(!ms || json_object_get_type(ms) != json_type_array) return;
  if(json_object_array_length(ms) > 0) {
    json_object *first = json_object_array_get_idx(ms, 0);
    if(first && json_object_get_type(first) == json_type_object && GS(first, "role") && !strcmp(GS(first, "role"), "system")) {
      char *sp = build_system_prompt();
      A(first, "content", S(sp));
      free(sp);
      return;
    }
  }
  /* No system message at the front: prepend one. */
  json_object *nm = json_object_new_array();
  json_object_array_add(nm, make_system_message());
  for(size_t i = 0; i < json_object_array_length(ms); i++)
    json_object_array_add(nm, json_object_get(json_object_array_get_idx(ms, (int)i)));
  A(SSN, "messages", nm);
}

void session_tools_changed(void) {
  if(!SSN) return;
  A(SSN, "tools", tool_build_schema());
  refresh_system_message();
  session_save();
}

void sync_globals_from_session(void) {
  const char *s;
  if(!SSN) return;
  if((s = GS(SSN, "model")) && *s && (!MOD || strcmp(MOD, s))) {
    setstr(&MOD, s);
    CFG_SRC[CK_MODEL] = CFG_SRC_SESSION;
  }
  if((s = GS(SSN, "reasoning_effort")) && *s && (!RSN || strcmp(RSN, s))) {
    setstr(&RSN, s);
    CFG_SRC[CK_REASONING] = CFG_SRC_SESSION;
  }
  if(G(SSN, "temperature")) {
    double t = GD(SSN, "temperature", TEMP);
    if(t != TEMP) { TEMP = t; CFG_SRC[CK_TEMPERATURE] = CFG_SRC_SESSION; }
  }
}

/* ------------------------------------------------------------------------- */
/* Session helpers: usage, defaults, resume, export                          */

/* Session usage totals gathered so far (zero when nothing was recorded). */
void usage_totals(long long *pt, long long *ct, long long *tt, int *reqs) {
  json_object *us = SSN ? G(SSN, "usage") : 0;
  if(pt) *pt = us ? jll(us, "prompt_tokens") : 0;
  if(ct) *ct = us ? jll(us, "completion_tokens") : 0;
  if(tt) *tt = us ? jll(us, "total_tokens") : 0;
  if(reqs) *reqs = us ? (int)jll(us, "requests") : 0;
}

void record_usage(json_object *u) {
  if(!SSN || !u || json_object_get_type(u) != json_type_object) return;
  json_object *us = G(SSN, "usage");
  if(!us || json_object_get_type(us) != json_type_object) {
    us = json_object_new_object();
    A(SSN, "usage", us);
  }
  long long pt = jll(u, "prompt_tokens"), ct = jll(u, "completion_tokens"), tt = jll(u, "total_tokens");
  if(!tt) tt = pt + ct;
  long long cached = 0;
  json_object *det = G(u, "prompt_tokens_details");
  if(det && json_object_get_type(det) == json_type_object) cached = jll(det, "cached_tokens");
  if(!cached) cached = jll(u, "cached_tokens");
  A(us, "requests", json_object_new_int64(jll(us, "requests") + 1));
  A(us, "prompt_tokens", json_object_new_int64(jll(us, "prompt_tokens") + pt));
  A(us, "completion_tokens", json_object_new_int64(jll(us, "completion_tokens") + ct));
  A(us, "total_tokens", json_object_new_int64(jll(us, "total_tokens") + tt));
  A(us, "cached_tokens", json_object_new_int64(jll(us, "cached_tokens") + cached));
  session_save();
}

void sync_session_defaults(void) {
  if(!SSN) return;
  tuck_init();
  if(!G(SSN, "codemode_store") || json_object_get_type(G(SSN, "codemode_store")) != json_type_object)
    A(SSN, "codemode_store", json_object_new_object());
  tool_custom_load_layers();
  A(SSN, "tools", tool_build_schema());
  A(SSN, "stream", B(STREAM));
  A(SSN, "tool_choice", S("auto"));
  refresh_system_message();
  session_save();
}

void reset_current_session(const char *name) {
  json_object *ms = G(SSN, "messages");
  json_object *nm = json_object_new_array();
  if(ms && json_object_get_type(ms) == json_type_array && json_object_array_length(ms))
    json_object_array_add(nm, json_object_get(json_object_array_get_idx(ms, 0)));
  else
    json_object_array_add(nm, make_system_message());
  A(SSN, "messages", nm);
  A(SSN, "codemode_store", json_object_new_object());
  json_object_object_del(SSN, "compaction");
  json_object_object_del(SSN, "usage");
  if(name && *name) A(SSN, "name", S(name));
  else json_object_object_del(SSN, "name");
  ensure_session_id(1);
  A(SSN, "tools", tool_build_schema());
  refresh_system_message();
  session_save();
}

typedef struct { char *file; time_t mtime; } SESS_ROW;

int session_json_name(const char *name, size_t *stem_len) {
  size_t l = strlen(name);
  if(l < 6 || strcmp(name + l - 5, ".json")) return 0;
  if(stem_len) *stem_len = l - 5;
  return 1;
}

static int sess_row_cmp(const void *a, const void *b) {
  const SESS_ROW *x = a, *y = b;
  if(x->mtime != y->mtime) return x->mtime < y->mtime ? 1 : -1;
  return strcmp(x->file, y->file);
}

static void session_first_prompt(json_object *o, char *out, size_t n) {
  out[0] = 0;
  json_object *ms = G(o, "messages");
  if(!ms || json_object_get_type(ms) != json_type_array) return;
  const char *text = 0;
  for(size_t i = 0; i < json_object_array_length(ms) && !text; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    const char *content = GS(m, "content");
    if(role && content && *content && !strcmp(role, "user")) text = content;
  }
  if(!text) return;
  size_t max = n > 4 ? n - 4 : 0, len = strlen(text), take = len < max ? len : max;
  if(len > take)
    while(take > 0 && ((unsigned char)text[take] & 0xC0) == 0x80) take--;
  if(take) oneline(out, n, text, take);
  if(len > take && max) strcat(out, "...");
}

json_object *sessions_list_at(const char *dir) {
  json_object *arr = json_object_new_array();
  if(!dir || !*dir) return arr;
  DIR *d = opendir(dir);
  if(!d) return arr;
  SESS_ROW *rows = 0;
  int n = 0, c = 0;
  struct dirent *e;
  while((e = readdir(d))) {
    if(!session_json_name(e->d_name, 0)) continue;
    if(n == c) { c = c ? c * 2 : 16; rows = xrealloc(rows, (size_t)c * sizeof *rows); }
    char *path = path_join(dir, e->d_name);
    struct stat st;
    time_t mt = path && stat(path, &st) == 0 ? st.st_mtime : 0;
    free(path);
    rows[n].file = xstrdup(e->d_name);
    rows[n].mtime = mt;
    n++;
  }
  closedir(d);
  if(n > 1) qsort(rows, (size_t)n, sizeof *rows, sess_row_cmp);
  for(int i = 0; i < n; i++) {
    char *path = path_join(dir, rows[i].file);
    json_object *o = read_json_object_file(path);
    if(o) {
      json_object *ms = G(o, "messages");
      if(ms && json_object_get_type(ms) == json_type_array && session_has_conversation(o)) {
        char date[32] = "-";
        struct tm tmv;
        if(rows[i].mtime && localtime_r(&rows[i].mtime, &tmv))
          strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tmv);
        char summary[96];
        session_first_prompt(o, summary, sizeof summary);
        const char *sid = GS(o, "session_id");
        const char *nm = GS(o, "name");
        char *tmp = 0;
        if(!sid || !*sid) {
          size_t bl = strlen(rows[i].file);
          tmp = xstrndup(rows[i].file, bl - 5);
          sid = tmp;
        }
        json_object *row = json_object_new_object();
        A(row, "date", S(date));
        A(row, "id", S(sid));
        A(row, "name", S((nm && *nm) ? nm : "-"));
        A(row, "messages", N((int)json_object_array_length(ms)));
        A(row, "summary", S(*summary ? summary : "-"));
        const char *ps = GS(o, "parent_session");
        if(ps && *ps) A(row, "parent_session", S(ps));
        json_object_array_add(arr, row);
        free(tmp);
      }
      json_object_put(o);
    }
    free(path);
    free(rows[i].file);
  }
  free(rows);
  return arr;
}

json_object *sessions_list(void) { return sessions_list_at(SDIR); }

static char *find_session_file(const char *arg) {
  if(!SDIR || !arg || !*arg) return 0;
  DIR *d = opendir(SDIR);
  if(!d) return 0;
  struct dirent *e;
  char *found = 0;
  size_t al = strlen(arg);
  while(!found && (e = readdir(d))) {
    size_t stem = 0;
    if(!session_json_name(e->d_name, &stem)) continue;
    char *base = xstrndup(e->d_name, stem);
    char *path = path_join(SDIR, e->d_name);
    int match = !strcmp(base, arg);
    if(!match) {
      json_object *o = read_json_object_file(path);
      if(o) {
        const char *sid = GS(o, "session_id");
        const char *nm = GS(o, "name");
        if(nm && !strcmp(nm, arg)) match = 1;
        if(!match && sid && !strcmp(sid, arg)) match = 1;
        if(!match && sid && al >= 4 && !strncmp(sid, arg, al)) match = 1;
        json_object_put(o);
      }
    }
    if(match) found = path;
    else free(path);
    free(base);
  }
  closedir(d);
  return found;
}

int resume_session(const char *arg) {
  char *path = find_session_file(arg);
  if(!path) return 0;
  session_save();
  int ok = session_load_file(path);
  free(path);
  if(!ok) return 0;
  ensure_session_id(0);
  sync_globals_from_session();
  sync_session_defaults();
  return 1;
}

/* Attaches .soloua_sessions/<id>.json as a pinned session; an empty id
   starts a fresh pinned session. The caller syncs globals and defaults. */
int session_attach(const char *id) {
  if(!id || !*id) {
    SOLOUA_CUR->session_pinned = 1;
    create_session();
    ensure_session_id(1);
    return 0;
  }
  if(!SDIR || !valid_session_id(id)) return 1;
  BUF b; bg(&b);
  bf(&b, "%s/%s.json", SDIR, id);
  if(!path_exists(b.p)) { bfree(&b); return 1; }
  int ok = session_load_file(b.p);
  bfree(&b);
  if(!ok) return 2;
  /* The pinned session id is the file's own name, whatever the file says. */
  A(SSN, "session_id", S(id));
  SOLOUA_CUR->session_pinned = 1;
  return 0;
}

void fork_session(const char *name) {
  session_save();
  ensure_session_id(1);
  if(name && *name) A(SSN, "name", S(name));
  session_save();
}

void session_tails(const char **last_user, const char **last_assistant) {
  const char *lu = 0, *la = 0;
  json_object *ms = SSN ? G(SSN, "messages") : 0;
  if(ms && json_object_get_type(ms) == json_type_array) {
    for(size_t i = 0; i < json_object_array_length(ms); i++) {
      json_object *m = json_object_array_get_idx(ms, (int)i);
      if(!m || json_object_get_type(m) != json_type_object) continue;
      const char *role = GS(m, "role");
      const char *content = GS(m, "content");
      if(!role || !content || !*content) continue;
      if(!strcmp(role, "user")) lu = content;
      else if(!strcmp(role, "assistant")) la = content;
    }
  }
  if(last_user) *last_user = lu;
  if(last_assistant) *last_assistant = la;
}

static void html_escape_append(BUF *b, const char *s) {
  if(!s) return;
  for(; *s; s++) {
    switch(*s) {
      case '&': bs(b, "&amp;"); break;
      case '<': bs(b, "&lt;"); break;
      case '>': bs(b, "&gt;"); break;
      case '"': bs(b, "&quot;"); break;
      default: ba(b, s, 1); break;
    }
  }
}

static void export_block(BUF *b, int html, const char *title, const char *text) {
  if(!text) return;
  if(html) {
    bs(b, "<h2>");
    html_escape_append(b, title ? title : "");
    bs(b, "</h2><pre>");
    html_escape_append(b, text);
    bs(b, "</pre>\n");
  } else {
    bf(b, "## %s\n\n", title ? title : "");
    bs(b, text);
    if(*text && text[strlen(text) - 1] != '\n') ba(b, "\n", 1);
    ba(b, "\n", 1);
  }
}

int export_session(const char *path) {
  if(!SSN || !path || !*path) return -1;
  const char *dot = strrchr(path, '.');
  int isjson = dot && !strcasecmp(dot, ".json");
  int ismd = dot && !strcasecmp(dot, ".md");
  BUF b; bg(&b);
  if(isjson) {
    const char *j = json_object_to_json_string_ext(SSN, JSON_C_TO_STRING_PRETTY);
    bs(&b, j ? j : "{}");
    ba(&b, "\n", 1);
  } else {
    int html = !ismd;
    const char *sid = GS(SSN, "session_id");
    const char *name = GS(SSN, "name");
    const char *model = GS(SSN, "model");
    time_t t = time(0);
    struct tm tmv;
    char date[64] = "";
    if(localtime_r(&t, &tmv)) strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S", &tmv);
    if(html) {
      bs(&b, "<!doctype html>\n<html><head><meta charset=\"utf-8\"><title>Soloua session</title>"
             "<style>body{font-family:system-ui,sans-serif;max-width:900px;margin:2em auto;padding:0 1em;}"
             "pre{white-space:pre-wrap;background:#f6f6f6;padding:.7em;border-radius:6px;}"
             "h2{margin-top:1.5em;}</style></head><body>\n<h1>Soloua session</h1>\n<ul>\n");
      bs(&b, "<li>session_id: "); html_escape_append(&b, sid ? sid : ""); bs(&b, "</li>\n");
      bs(&b, "<li>name: "); html_escape_append(&b, name ? name : "-"); bs(&b, "</li>\n");
      bs(&b, "<li>model: "); html_escape_append(&b, model ? model : "-"); bs(&b, "</li>\n");
      bs(&b, "<li>exported: "); html_escape_append(&b, date); bs(&b, "</li>\n</ul>\n");
    } else {
      bf(&b, "# Soloua session\n\n- session_id: %s\n- name: %s\n- model: %s\n- exported: %s\n\n",
         sid ? sid : "", name ? name : "-", model ? model : "-", date);
    }
    json_object *ms = G(SSN, "messages");
    if(ms && json_object_get_type(ms) == json_type_array) {
      for(size_t i = 0; i < json_object_array_length(ms); i++) {
        json_object *m = json_object_array_get_idx(ms, (int)i);
        if(!m || json_object_get_type(m) != json_type_object) continue;
        const char *role = GS(m, "role");
        const char *content = GS(m, "content");
        const char *reasoning = GS(m, "reasoning");
        if(!reasoning) reasoning = GS(m, "reasoning_content");
        if(content && *content) export_block(&b, html, role ? role : "message", content);
        if(reasoning && *reasoning) export_block(&b, html, "reasoning", reasoning);
        json_object *tc = G(m, "tool_calls");
        if(tc && json_object_get_type(tc) == json_type_array) {
          const char *js = json_object_to_json_string_ext(tc, JSON_C_TO_STRING_PRETTY);
          export_block(&b, html, "tool_calls", js ? js : "");
        }
      }
    }
    if(html) bs(&b, "</body></html>\n");
  }
  int rc = write_file_all(path, b.p ? b.p : "", b.n, 1);
  bfree(&b);
  return rc == 0 ? 0 : -1;
}

/* Cached /models IDs, fetched lazily for completion and refreshed on endpoint change. */
void free_models(void) {
  for(int i = 0; i < NMODELS; i++) free(MODELS[i]);
  free(MODELS);
  SOLOUA_CUR->models = 0;
  SOLOUA_CUR->nmodels = 0;
}

void refresh_models(void) {
  json_object *r = provider_get("/models");
  if(!r) return;
  const char *s = GS(r, "content");
  json_object *d = s && *s ? json_tokener_parse(s) : 0;
  json_object *arr = d ? G(d, "data") : 0;
  if(arr && json_object_get_type(arr) == json_type_array) {
    size_t n = json_object_array_length(arr);
    free_models();
    SOLOUA_CUR->models = calloc(n ? n : 1, sizeof *MODELS);
    for(size_t i = 0; i < n && MODELS; i++) {
      const char *id = GS(json_object_array_get_idx(arr, (int)i), "id");
      if(id && *id) {
        MODELS[NMODELS] = xstrdup(id);
        SOLOUA_CUR->nmodels = NMODELS + 1;
      }
    }
  }
  if(d) json_object_put(d);
  json_object_put(r);
}
