/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua CLI: a REPL front end over libsoloua. It renders events and
  operation results and never touches engine internals.
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "libsoloua.h"
#include "util.h"
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <getopt.h>
#include <readline/readline.h>
#include <readline/history.h>

static soloua_ctx *CAS = 0;
static volatile sig_atomic_t STOP = 0;
static int QUIT = 0;
static int TTY = 0;
static int CLR = 1;
static int R_VERBOSE = 0;
static int R_TIMEOUT = 120;
static int REASONING_COLOR = 2;
static int TOOL_COLOR = 4;
static char *HISTORY_FILE = 0;
#define HISTORY_MAX 1000

/* Per-request rendering state machine. */
enum { RSN_NONE = 0, RSN_VERBOSE, RSN_COMPACT, RSN_DONE };
static struct {
  int live;       /* SSE stream started */
  int text_line;  /* text_delta printed and no trailing newline yet */
  char last_char;
  int reason;     /* RSN_* */
} R;

#define ER (CLR ? "\r\e[K" : "")
#define GRY "\e[90m"
#define YEL "\e[33m"
#define RED "\e[31m"
#define BLD "\e[1;37m"
#define OF "\e[0m"

static void onint(int s) { (void)s; STOP = 1; if(CAS) soloua_cancel(CAS); }
/* Clear the signal-visible global before freeing: a signal during close must
   not reach a freed context. */
static void close_engine(void) {
  soloua_ctx *c = CAS;
  CAS = 0;
  soloua_close(c);
}
static int ci_hook(void) {
  if(STOP) { rl_replace_line("", 1); rl_redisplay(); }
  return 0;
}

static void rtrim(char *s) { size_t n = strlen(s); while(n && isspace((unsigned char)s[n - 1])) s[--n] = 0; }
static void oneline(char *dst, size_t n, const char *s, size_t max) {
  size_t i = 0;
  if(!n) return;
  if(max >= n) max = n - 1;
  for(; s && s[i] && i < max; i++) {
    unsigned char c = (unsigned char)s[i];
    dst[i] = (c < 0x20 || c == 0x7f) ? ' ' : s[i];
  }
  dst[i] = 0;
}

/* ------------------------------------------------------------------------- */
/* Compact-mode live status: one line for consecutive tool uses and one for
   accumulated reasoning, redrawn in place on a terminal. */

typedef struct {
  int tools;
  BUF names;
  size_t reason_len;
  BUF reason_tail;
  int drawn;
  double last_draw;
} STATUS;

static STATUS ST;

static int term_width(void) {
  struct winsize ws;
  const char *c;
  int v;
  if(isatty(1) && ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
  c = getenv("COLUMNS");
  v = c ? atoi(c) : 0;
  return v > 0 ? v : 120;
}

/* Display width upper bound: ASCII is one column and every non-ASCII code
   point is counted as two, so wide or ambiguous characters never make a
   status line wrap and desynchronise the in-place redraw. */
static size_t u8_step(const char *s, int *cols) {
  const unsigned char *u = (const unsigned char *)s;
  size_t n, k;
  if(u[0] < 0x80) { *cols = 1; return 1; }
  if((u[0] & 0xE0) == 0xC0) n = 2;
  else if((u[0] & 0xF0) == 0xE0) n = 3;
  else if((u[0] & 0xF8) == 0xF0) n = 4;
  else { *cols = 1; return 1; }
  for(k = 1; k < n; k++)
    if((u[k] & 0xC0) != 0x80) { *cols = 1; return 1; }
  *cols = 2;
  return n;
}

static void trim_last_unit(char *dst, size_t *jp, int *colsp) {
  size_t j = *jp, start;
  if(!j) return;
  start = j - 1;
  while(start > 0 && ((unsigned char)dst[start] & 0xC0) == 0x80) start--;
  *colsp -= ((unsigned char)dst[start] < 0x80) ? 1 : 2;
  *jp = start;
}

static void trunc_text(char *dst, size_t dn, const char *src, int max) {
  size_t i = 0, j = 0;
  int cols = 0;
  if(!dn) return;
  if(!src) src = "";
  if(max < 0) max = 0;
  while(src[i]) {
    int w;
    size_t step = u8_step(src + i, &w);
    if(cols + w > max || j + step >= dn) break;
    memcpy(dst + j, src + i, step);
    i += step;
    j += step;
    cols += w;
  }
  if(!src[i]) { dst[j] = 0; return; }
  if(max >= 3) {
    while(j > 0 && cols + 3 > max) trim_last_unit(dst, &j, &cols);
    if(cols + 3 <= max && j + 4 <= dn) { memcpy(dst + j, "...", 4); j += 3; }
  }
  dst[j] = 0;
}

static void suffix_ellipsis(char *dst, size_t dn, const char *src, int max) {
  size_t i = 0, end, pos, j = 0, cap;
  int total = 0, cols = 0;
  if(!dn) return;
  if(!src) src = "";
  if(max < 0) max = 0;
  end = strlen(src);
  while(src[i]) {
    int w;
    i += u8_step(src + i, &w);
    total += w;
  }
  if(total <= max && end < dn) { memcpy(dst, src, end + 1); return; }
  cap = max >= 3 ? (size_t)max - 3 : (size_t)max;
  if(dn > 4 && end > dn - 4) end = dn - 4;
  if(dn <= 4) { dst[0] = 0; return; }
  pos = end;
  while(pos > 0) {
    size_t start = pos - 1;
    int w;
    while(start > 0 && ((unsigned char)src[start] & 0xC0) == 0x80) start--;
    w = ((unsigned char)src[start] < 0x80) ? 1 : 2;
    if(cols + w > (int)cap) break;
    cols += w;
    pos = start;
  }
  memcpy(dst, src + pos, end - pos);
  j = end - pos;
  if(pos > 0 && max >= 3) { memcpy(dst + j, "...", 4); j += 3; }
  dst[j] = 0;
}

static void fmt_compact(char *out, size_t n, long long v) {
  const char *unit = "";
  char num[32];
  double d;
  size_t len;
  if(v < 0) { snprintf(out, n, "%lld", v); return; }
  if(v >= 1000000000LL) { d = (double)v / 1000000000.0; unit = "b"; }
  else if(v >= 1000000LL) { d = (double)v / 1000000.0; unit = "m"; }
  else if(v >= 1000LL) { d = (double)v / 1000.0; unit = "k"; }
  else { snprintf(out, n, "%lld", v); return; }
  snprintf(num, sizeof num, "%.1f", d);
  len = strlen(num);
  if(len >= 2 && num[len - 1] == '0' && num[len - 2] == '.') num[len - 2] = 0;
  snprintf(out, n, "%s%s", num, unit);
}

static void fmt_duration(char *out, size_t n, double secs) {
  long long s;
  if(secs < 0) secs = 0;
  if(secs < 60.0) { snprintf(out, n, "%.2fs", secs); return; }
  s = (long long)secs;
  if(s < 3600) snprintf(out, n, "%lldm%llds", s / 60, s % 60);
  else if(s < 86400) snprintf(out, n, "%lldh%lldm", s / 3600, (s % 3600) / 60);
  else snprintf(out, n, "%lldd%lldh", s / 86400, (s % 3600) / 3600);
}

static void buf_keep_tail(BUF *b, size_t max) {
  size_t drop;
  if(b->n <= max) return;
  drop = b->n - max;
  while(b->p[drop] && ((unsigned char)b->p[drop] & 0xC0) == 0x80) drop++;
  memmove(b->p, b->p + drop, b->n - drop + 1);
  b->n -= drop;
}

static void status_build_tool(char *line, size_t ln) {
  int width = term_width();
  int max = width > 1 ? width - 1 : 0;
  char full[8192];
  if(!ln) return;
  line[0] = 0;
  if(!max || ST.tools <= 0) return;
  snprintf(full, sizeof full, "--- tool use(%d): %s", ST.tools, ST.names.n ? ST.names.p : "");
  trunc_text(line, ln, full, max);
}

static void status_build_reason(char *line, size_t ln) {
  int width = term_width();
  int max = width > 1 ? width - 1 : 0;
  char cnt[32], prefix[96], content[2048], rs[2048], full[4096];
  size_t plen;
  if(!ln) return;
  line[0] = 0;
  if(!max || ST.reason_len <= 0) return;
  fmt_compact(cnt, sizeof cnt, (long long)ST.reason_len);
  snprintf(prefix, sizeof prefix, "--- Reasoning(%s): ", cnt);
  oneline(content, sizeof content, ST.reason_tail.n ? ST.reason_tail.p : "", sizeof content - 1);
  plen = strlen(prefix);
  if(plen >= (size_t)max) {
    trunc_text(line, ln, prefix, max);
    return;
  }
  suffix_ellipsis(rs, sizeof rs, content, max - (int)plen);
  snprintf(full, sizeof full, "%s%s", prefix, rs);
  trunc_text(line, ln, full, max);
}

static void status_emit_line(const char *line, int color) {
  if(!line || !*line) return;
  if(!CLR) { fputs(line, stdout); return; }
  printf("\e[38;5;%dm", color);
  fputs(line, stdout);
  fputs(OF, stdout);
}

static void status_reset_state(void) {
  ST.tools = 0;
  if(ST.names.p) ST.names.p[0] = 0;
  ST.names.n = 0;
  ST.reason_len = 0;
  if(ST.reason_tail.p) ST.reason_tail.p[0] = 0;
  ST.reason_tail.n = 0;
  ST.last_draw = 0;
}

static void status_erase(void) {
  int i;
  if(!TTY || !ST.drawn) return;
  for(i = 0; i < ST.drawn; i++) {
    printf("\r\e[K");
    if(i + 1 < ST.drawn) printf("\e[1A");
  }
  fflush(stdout);
  ST.drawn = 0;
}

static void status_draw(int force) {
  char tl[4096], rl[4096];
  int n = 0;
  double now;
  if(!TTY) return;
  now = now_mono();
  if(!force && ST.last_draw > 0 && now - ST.last_draw < 0.05) return;
  status_build_tool(tl, sizeof tl);
  status_build_reason(rl, sizeof rl);
  status_erase();
  if(!tl[0] && !rl[0]) return;
  if(tl[0]) { status_emit_line(tl, TOOL_COLOR); n++; }
  if(tl[0] && rl[0]) putchar('\n');
  if(rl[0]) { status_emit_line(rl, REASONING_COLOR); n++; }
  fflush(stdout);
  ST.drawn = n;
  ST.last_draw = now;
}

static void status_add_tool(const char *name) {
  char clean[128];
  if(!name || !*name) return;
  oneline(clean, sizeof clean, name, sizeof clean - 1);
  if(!*clean) return;
  ST.tools++;
  if(ST.names.n) bs(&ST.names, ", ");
  bs(&ST.names, clean);
  status_draw(1);
}

static void status_add_reasoning(const char *txt) {
  if(!txt || !*txt) return;
  ST.reason_len += strlen(txt);
  bs(&ST.reason_tail, txt);
  buf_keep_tail(&ST.reason_tail, 1024);
  status_draw(0);
}

static void status_commit(void) {
  char tl[4096], rl[4096];
  if(TTY) {
    status_draw(1);
    if(ST.drawn) {
      putchar('\n');
      fflush(stdout);
      ST.drawn = 0;
    }
  } else {
    status_build_tool(tl, sizeof tl);
    status_build_reason(rl, sizeof rl);
    if(tl[0]) {
      status_emit_line(tl, TOOL_COLOR);
      putchar('\n');
    }
    if(rl[0]) {
      status_emit_line(rl, REASONING_COLOR);
      putchar('\n');
    }
    fflush(stdout);
  }
  status_reset_state();
}

static void status_free(void) {
  bfree(&ST.names);
  bfree(&ST.reason_tail);
  memset(&ST, 0, sizeof ST);
}

/* ------------------------------------------------------------------------- */
/* Event rendering                                                           */

static long long jll(json_object *o, const char *k) {
  json_object *v = G(o, k);
  if(!v) return 0;
  if(json_object_get_type(v) == json_type_int) return (long long)json_object_get_int64(v);
  if(json_object_get_type(v) == json_type_double) return (long long)json_object_get_double(v);
  return 0;
}

static void print_tool_preview(const char *name, json_object *args) {
  char prev[300];
  if(!name) return;
  if(!strcmp(name, "bash")) {
    const char *cmd = GS(args, "command");
    if(cmd) {
      oneline(prev, sizeof prev, cmd, sizeof prev - 1);
      printf("%s--- bash: %s%s\n", CLR ? YEL : "", prev, CLR ? OF : "");
    } else printf("%s--- bash%s\n", CLR ? YEL : "", CLR ? OF : "");
  } else if(!strcmp(name, "codemode")) {
    const char *code = GS(args, "code");
    oneline(prev, sizeof prev, code ? code : "", sizeof prev - 1);
    printf("%s--- codemode: %s (%zu chars Lua)%s\n", CLR ? YEL : "", prev, code ? strlen(code) : 0, CLR ? OF : "");
  } else {
    const char *js = args ? json_object_to_json_string_ext(args, JSON_C_TO_STRING_PLAIN) : "";
    oneline(prev, sizeof prev, js ? js : "", 260);
    printf("%s--- %s: %s%s\n", CLR ? YEL : "", name, prev, CLR ? OF : "");
  }
  fflush(stdout);
}

static void render_reason_end(void) {
  if(R.reason == RSN_VERBOSE) {
    printf("%s\n%s--- reasoning end ---%s\n\n", CLR ? OF : "", CLR ? GRY : "", CLR ? OF : "");
    fflush(stdout);
  } else if(R.reason == RSN_COMPACT && R.live) {
    status_draw(1);
  }
  R.reason = RSN_DONE;
}

/* Subagent progress: nested events carry the parent tool call id in "sub".
   The REPL shows the subagent's tool activity as gray `  | ` lines; its text
   stays out of the transcript because the parent model gets the final reply
   as the tool result. */
static void nested_line(const char *text, int error) {
  if(!text || !*text) return;
  if(TTY) status_erase();
  printf("%s  | %s%s\n", CLR ? (error ? RED : GRY) : "", text, CLR ? OF : "");
  fflush(stdout);
  if(TTY && (ST.tools > 0 || ST.reason_len > 0)) status_draw(1);
}

static void handle_nested_event(json_object *o, const char *type) {
  char line[512], prev[300];
  if(!strcmp(type, "tool_start")) {
    const char *name = GS(o, "name");
    json_object *args = G(o, "args");
    const char *js = args ? json_object_to_json_string_ext(args, JSON_C_TO_STRING_PLAIN) : "";
    oneline(prev, sizeof prev, js ? js : "", sizeof prev - 1);
    snprintf(line, sizeof line, "%s: %s", name ? name : "tool", prev);
    nested_line(line, 0);
  } else if(!strcmp(type, "tool_end")) {
    if(GB(o, "is_error", 0)) {
      const char *name = GS(o, "name");
      const char *out = GS(o, "output");
      oneline(prev, sizeof prev, out ? out : "", sizeof prev - 1);
      snprintf(line, sizeof line, "%s error: %s", name ? name : "tool", prev);
      nested_line(line, 1);
    }
  } else if(!strcmp(type, "notice")) {
    nested_line(GS(o, "text"), 0);
  }
}

static void handle_event(void *ud, const char *ev) {
  (void)ud;
  json_object *o = ev && *ev ? json_tokener_parse(ev) : 0;
  const char *type;
  if(!o || json_object_get_type(o) != json_type_object) { if(o) json_object_put(o); return; }
  type = GS(o, "type");
  if(!type) { json_object_put(o); return; }
  if(GS(o, "sub")) {
    handle_nested_event(o, type);
    json_object_put(o);
    return;
  }
  if(!strcmp(type, "request")) {
    memset(&R, 0, sizeof R);
    if(R_VERBOSE) {
      printf("%s%s...requesting...%s", CLR ? BLD : "", CLR ? GRY : "", CLR ? OF : "");
      fflush(stdout);
    }
  } else if(!strcmp(type, "stream_start")) {
    R.live = 1;
    if(R_VERBOSE) { printf("%s", ER); fflush(stdout); }
  } else if(!strcmp(type, "response_ready")) {
    if(R_VERBOSE && !GB(o, "live", 0)) { printf("%s", ER); fflush(stdout); }
  } else if(!strcmp(type, "reasoning")) {
    const char *t = GS(o, "text");
    if(R.reason == RSN_DONE) {
      /* Reasoning was already closed; ignore late deltas. */
    } else if(R_VERBOSE) {
      if(R.reason != RSN_VERBOSE) {
        R.reason = RSN_VERBOSE;
        printf("\n%s--- reasoning start ---%s\n%s", CLR ? GRY : "", CLR ? OF : "", CLR ? GRY : "");
        fflush(stdout);
      }
      printf("%s", t ? t : "");
      fflush(stdout);
    } else {
      R.reason = RSN_COMPACT;
      status_add_reasoning(t ? t : "");
    }
  } else if(!strcmp(type, "reasoning_end")) {
    if(R.reason != RSN_DONE) render_reason_end();
  } else if(!strcmp(type, "text_delta")) {
    const char *t = GS(o, "text");
    if(!t || !*t) {
      /* empty delta */
    } else {
      if(R.reason != RSN_DONE) render_reason_end();
      if(!R_VERBOSE) status_commit();
      printf("%s", t);
      fflush(stdout);
      R.text_line = 1;
      R.last_char = t[strlen(t) - 1];
    }
  } else if(!strcmp(type, "text_end")) {
    if(R.text_line && R.last_char != '\n') { putchar('\n'); fflush(stdout); }
    R.text_line = 0;
    R.last_char = 0;
  } else if(!strcmp(type, "text")) {
    const char *t = GS(o, "text");
    if(t && *t) {
      if(!R_VERBOSE) status_commit();
      printf("%s", t);
      if(t[strlen(t) - 1] != '\n') puts("");
      fflush(stdout);
    }
  } else if(!strcmp(type, "tool_start")) {
    const char *name = GS(o, "name");
    json_object *args = G(o, "args");
    if(!R_VERBOSE) status_add_tool(name);
    else print_tool_preview(name, args);
  } else if(!strcmp(type, "tool_end")) {
    if(GB(o, "is_error", 0)) {
      const char *name = GS(o, "name");
      const char *out = GS(o, "output");
      char prev[300];
      if(!R_VERBOSE) status_commit();
      oneline(prev, sizeof prev, out ? out : "", 260);
      printf("%s--- %s error: %s%s\n", CLR ? GRY : "", name ? name : "tool", prev, CLR ? OF : "");
      fflush(stdout);
    }
  } else if(!strcmp(type, "notice")) {
    const char *t = GS(o, "text");
    if(!R_VERBOSE) status_commit();
    puts(t ? t : "");
  } else if(!strcmp(type, "provider_error")) {
    const char *method = GS(o, "method"), *path = GS(o, "path");
    const char *ep = GS(o, "endpoint"), *msg = GS(o, "message"), *body = GS(o, "body");
    if(!R_VERBOSE) status_commit();
    printf("%s--- provider error: %s %s%s -> %s%s%s%s\n", CLR ? RED : "",
           method ? method : "", ep ? ep : "", path ? path : "",
           msg ? msg : "request failed",
           (body && *body) ? ": " : "", body ? body : "", CLR ? OF : "");
    fflush(stdout);
  } else if(!strcmp(type, "context_compacted")) {
    printf("--- context compacted: %lld -> %lld tokens, kept from #%lld ---\n",
           jll(o, "before"), jll(o, "after"), jll(o, "kept_from"));
    fflush(stdout);
  } else if(!strcmp(type, "turn_end")) {
    const char *model = GS(o, "model");
    char tag[160] = "", dur[32] = "", toks[32] = "", ptoks[32] = "", ctoks[32] = "";
    if(!R_VERBOSE) status_commit();
    fmt_duration(dur, sizeof dur, GD(o, "duration", 0));
    if(model && *model) snprintf(tag, sizeof tag, "[%s] ", model);
    int reqs = GN(o, "requests", 0);
    if(reqs) {
      fmt_compact(toks, sizeof toks, jll(o, "total_tokens"));
      fmt_compact(ptoks, sizeof ptoks, jll(o, "prompt_tokens"));
      fmt_compact(ctoks, sizeof ctoks, jll(o, "completion_tokens"));
      printf("%s--- %sturn: %s, %d reqs, tokens: %s (prompt %s, completion %s)%s\n",
             CLR ? GRY : "", tag, dur, reqs, toks, ptoks, ctoks, CLR ? OF : "");
    } else printf("%s--- %sturn: %s%s\n", CLR ? GRY : "", tag, dur, CLR ? OF : "");
    fflush(stdout);
  }
  json_object_put(o);
}

/* ------------------------------------------------------------------------- */
/* Operations                                                                */

static json_object *op_call(const char *op, const char *args_json) {
  char *s = soloua_op(CAS, op, args_json);
  json_object *o = s ? json_tokener_parse(s) : 0;
  if(s) soloua_free(s);
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    return json_object_new_object();
  }
  return o;
}

static json_object *op_call_one(const char *op, const char *key, const char *val) {
  json_object *a = json_object_new_object();
  const char *js;
  char *arg;
  json_object *r;
  A(a, key, S(val ? val : ""));
  js = json_object_to_json_string_ext(a, JSON_C_TO_STRING_PLAIN);
  arg = xstrdup(js ? js : "{}");
  json_object_put(a);
  r = op_call(op, arg);
  free(arg);
  return r;
}

static json_object *status_op(void) {
  json_object *st = op_call("status", 0);
  R_VERBOSE = GB(st, "verbose", 0);
  REASONING_COLOR = GN(st, "reasoning_color", 2);
  TOOL_COLOR = GN(st, "tool_color", 4);
  R_TIMEOUT = GN(st, "timeout", 120);
  return st;
}

/* ------------------------------------------------------------------------- */
/* Commands                                                                  */

typedef int (*CMDFN)(char *l);
typedef struct {
  const char *name;
  const char *args;
  const char *desc;
  unsigned flags;
  CMDFN fn;
} CMD;

#define CMD_HIDDEN 1u

static int cmd_help(char *l);
static int cmd_quit(char *l);
static int cmd_clear(char *l);
static int cmd_new(char *l);
static int cmd_resume(char *l);
static int cmd_fork(char *l);
static int cmd_export(char *l);
static int cmd_usage(char *l);
static int cmd_skills(char *l);
static int cmd_mcp(char *l);
static int cmd_plugins(char *l);
static int cmd_refresh(char *l);
static int cmd_compact(char *l);
static int cmd_context(char *l);
static int cmd_config(char *l);
static int cmd_models(char *l);
static int cmd_model(char *l);
static int cmd_reasoning(char *l);
static int cmd_verbose(char *l);
static int cmd_stream(char *l);
static int cmd_temperature(char *l);
static int cmd_name(char *l);
static int cmd_api_key(char *l);
static int cmd_endpoint(char *l);

static const CMD CMDS[] = {
  { "help", "", "this text", 0, cmd_help },
  { "quit", "", "exit", 0, cmd_quit },
  { "clear", "", "reset the conversation and store, keep system prompt and custom tools", 0, cmd_clear },
  { "new", "[name]", "start a fresh session (optional display name)", 0, cmd_new },
  { "resume", "[id|name]", "list sessions or resume one", 0, cmd_resume },
  { "fork", "[name]", "continue in a copy of the current session", 0, cmd_fork },
  { "export", "[path]", "export session as HTML (default), Markdown, or JSON", 0, cmd_export },
  { "usage", "", "show accumulated token usage for this session", 0, cmd_usage },
  { "skills", "", "list available Agent Skills", 0, cmd_skills },
  { "mcp", "", "list configured MCP servers and tools", 0, cmd_mcp },
  { "plugins", "[disable|enable <name>]", "list plugins, or disable/enable one at runtime", 0, cmd_plugins },
  { "refresh", "[tools|mcp|skills|plugins]", "reload runtime registries (default: all)", 0, cmd_refresh },
  { "compact", "", "compact older conversation history now (deterministic, no model call)", 0, cmd_compact },
  { "context", "", "show context window, budget, estimate and compaction state", 0, cmd_context },
  { "config", "[show|path|schema|init]", "show effective config or inspect schema/path/template", 0, cmd_config },
  { "models", "", "list models available at the endpoint", 0, cmd_models },
  { "model", "[id]", "show or switch the model for the rest of this session", 0, cmd_model },
  { "reasoning", "[level]", "show or set reasoning_effort (e.g. minimal, low, medium, high)", 0, cmd_reasoning },
  { "reasoning_effort", "[level]", "alias for /reasoning", CMD_HIDDEN, cmd_reasoning },
  { "verbose", "[on|off]", "toggle detailed reasoning and tool-call output", 0, cmd_verbose },
  { "stream", "[on|off]", "toggle SSE streaming responses", 0, cmd_stream },
  { "temperature", "[value]", "show or set the sampling temperature", 0, cmd_temperature },
  { "name", "[name]", "show or set the session display name", 0, cmd_name },
  { "api_key", "[key|null]", "show or set the key (null clears it)", 0, cmd_api_key },
  { "endpoint", "[url]", "show or set the API endpoint", 0, cmd_endpoint },
  { 0, 0, 0, 0, 0 }
};

static int cmd_count(void) {
  int n = 0;
  while(CMDS[n].name) n++;
  return n;
}

static void command_left(const CMD *c, char *out, size_t n) {
  if(c->args && *c->args) snprintf(out, n, "/%s %s", c->name, c->args);
  else snprintf(out, n, "/%s", c->name);
}

static size_t command_rows_width(void) {
  size_t w = 4;
  for(int i = 0; CMDS[i].name; i++) {
    if(CMDS[i].flags & CMD_HIDDEN) continue;
    size_t l = 1 + strlen(CMDS[i].name) + (CMDS[i].args && *CMDS[i].args ? 1 + strlen(CMDS[i].args) : 0);
    if(l > w) w = l;
  }
  return w;
}

static void print_command_rows(void) {
  size_t w = command_rows_width();
  for(int i = 0; CMDS[i].name; i++) {
    if(CMDS[i].flags & CMD_HIDDEN) continue;
    char left[96];
    command_left(&CMDS[i], left, sizeof left);
    printf("  %-*s  %s\n", (int)w, left, CMDS[i].desc);
  }
  printf("  %-*s  %s\n", (int)w, "!cmd", "run a shell command directly, no agent");
}

static void print_help_text(void) {
  puts("Commands:");
  print_command_rows();
  puts("Anything not starting with / or ! is sent to the agent as a task.");
  puts("Use -p/--prompt to skip the REPL: ask once, then exit, for scripts and pipes.");
  json_object *cmds = op_call("commands", 0);
  json_object *arr = G(cmds, "commands");
  if(arr && json_object_get_type(arr) == json_type_array && json_object_array_length(arr)) {
    puts("\nCustom commands:");
    for(size_t i = 0; i < json_object_array_length(arr); i++) {
      json_object *c = json_object_array_get_idx(arr, (int)i);
      printf("  /%-18s %s\n", GS(c, "name"), GS(c, "desc"));
    }
  }
  json_object_put(cmds);
}

static void config_usage(FILE *f) {
  fprintf(f, "Usage: soloua -C <path|schema|show|init>\n");
  fprintf(f, "       soloua --config-info=<path|schema|show|init>\n");
  fprintf(f, "  path    show config lookup order, selected file and load state\n");
  fprintf(f, "  schema  list every key, type, default and environment variable\n");
  fprintf(f, "  show    show effective values and where they came from (default)\n");
  fprintf(f, "  init    print a commented configuration template to stdout\n");
  fprintf(f, "Combine with -c/--config <file> to inspect a specific config file.\n");
  fprintf(f, "In the REPL: /config [path|schema|show|init]\n");
}

static void print_usage(void) {
  printf("Soloua %s: a minimal coding agent with a LuaJIT codemode.\n", SOLOUA_VERSION);
  puts("Usage: soloua [options]");
  puts("  -p, --prompt <text>  ask once and exit (non-interactive)");
  puts("  -r, --resume         resume the current .soloua_sess.json first");
  puts("  -c, --config <file>  use <file> as the config file");
  puts("  -C, --config-info <cmd>  config action: path, schema, show, or init");
  puts("  -h, --help           show this help and exit");
  puts("  -V, --version        show version and exit");
  puts("");
  puts("Without -p/--prompt Soloua starts the interactive REPL.");
  puts("Unexpected arguments and unknown options are errors.");
  puts("");
  puts("REPL commands:");
  print_command_rows();
  puts("Anything not starting with / or ! is sent to the agent as a task.");
  puts("");
  puts("Config file: -c/--config FILE, else $SOLOUA_CONFIG,");
  puts("  else $XDG_CONFIG_HOME/soloua/config, else $HOME/.config/soloua/config.");
  puts("Run `soloua -C schema` for all keys.");
  puts("See README.md and docs/config.md for details.");
}

static char *greeting_commands(void) {
  BUF b; bg(&b);
  bs(&b, "Commands:");
  for(int i = 0; CMDS[i].name; i++) {
    if(CMDS[i].flags & CMD_HIDDEN) continue;
    bf(&b, " /%s", CMDS[i].name);
  }
  return b.p ? b.p : xstrdup("Commands:");
}

/* Cached names for command completion. */
static char **GC_NAMES = 0;
static int NGC_NAMES = 0;
static char **GS_NAMES = 0;
static int NGS_NAMES = 0;

static void free_names(char ***names, int *n) {
  for(int i = 0; i < *n; i++) free((*names)[i]);
  free(*names);
  *names = 0;
  *n = 0;
}

static void load_completion_names(void) {
  free_names(&GC_NAMES, &NGC_NAMES);
  free_names(&GS_NAMES, &NGS_NAMES);
  json_object *cmds = op_call("commands", 0);
  json_object *carr = G(cmds, "commands");
  if(carr && json_object_get_type(carr) == json_type_array && json_object_array_length(carr)) {
    size_t n = json_object_array_length(carr);
    GC_NAMES = calloc(n, sizeof *GC_NAMES);
    for(size_t i = 0; GC_NAMES && i < n; i++) {
      const char *s = GS(json_object_array_get_idx(carr, (int)i), "name");
      if(s) GC_NAMES[NGC_NAMES++] = xstrdup(s);
    }
  }
  json_object_put(cmds);
  json_object *sk = op_call("skills", 0);
  json_object *sarr = G(sk, "skills");
  if(sarr && json_object_get_type(sarr) == json_type_array && json_object_array_length(sarr)) {
    size_t n = json_object_array_length(sarr);
    GS_NAMES = calloc(n, sizeof *GS_NAMES);
    for(size_t i = 0; GS_NAMES && i < n; i++) {
      const char *s = GS(json_object_array_get_idx(sarr, (int)i), "name");
      if(s) GS_NAMES[NGS_NAMES++] = xstrdup(s);
    }
  }
  json_object_put(sk);
}

static int command_name_reserved(const char *name) {
  for(int i = 0; CMDS[i].name; i++)
    if(!strcmp(CMDS[i].name, name)) return 1;
  return 0;
}

static int has_custom_name(const char *name) {
  for(int i = 0; i < NGC_NAMES; i++)
    if(!strcmp(GC_NAMES[i], name)) return 1;
  return 0;
}

static char *command_generator(const char *text, int state) {
  static int idx;
  static char **cands;
  static int ncand;
  size_t n = strlen(text);
  if(!state) {
    idx = 0;
    free_names(&cands, &ncand);
    load_completion_names();
    int nb = cmd_count();
    cands = calloc((size_t)(nb + NGC_NAMES + NGS_NAMES + 1), sizeof *cands);
    for(int i = 0; i < nb; i++) {
      char tmp[96];
      if(CMDS[i].flags & CMD_HIDDEN) continue;
      snprintf(tmp, sizeof tmp, "/%s", CMDS[i].name);
      cands[ncand++] = xstrdup(tmp);
    }
    for(int i = 0; i < NGC_NAMES; i++) {
      char tmp[96];
      snprintf(tmp, sizeof tmp, "/%s", GC_NAMES[i]);
      cands[ncand++] = xstrdup(tmp);
    }
    for(int i = 0; i < NGS_NAMES; i++) {
      char tmp[96];
      if(command_name_reserved(GS_NAMES[i]) || has_custom_name(GS_NAMES[i])) continue;
      snprintf(tmp, sizeof tmp, "/%s", GS_NAMES[i]);
      cands[ncand++] = xstrdup(tmp);
    }
  }
  while(cands && idx < ncand) {
    const char *c = cands[idx++];
    if(!strncmp(c, text, n)) return xstrdup(c);
  }
  return 0;
}

static char **MODEL_IDS = 0;
static int NMODEL_IDS = 0;
static int MODELS_FETCHED = 0;

static char *model_generator(const char *text, int state) {
  static int idx;
  size_t n = strlen(text);
  if(!state) {
    idx = 0;
    free_names(&MODEL_IDS, &NMODEL_IDS);
    /* Fetch model IDs on the first completion instead of at startup. */
    json_object *r;
    if(!MODELS_FETCHED) {
      MODELS_FETCHED = 1;
      json_object *a = json_object_new_object();
      A(a, "refresh", B(1));
      const char *js = json_object_to_json_string_ext(a, JSON_C_TO_STRING_PLAIN);
      char *arg = xstrdup(js ? js : "{}");
      json_object_put(a);
      r = op_call("model_ids", arg);
      free(arg);
    } else {
      r = op_call("model_ids", 0);
    }
    json_object *arr = G(r, "models");
    if(arr && json_object_get_type(arr) == json_type_array && json_object_array_length(arr)) {
      size_t k = json_object_array_length(arr);
      MODEL_IDS = calloc(k, sizeof *MODEL_IDS);
      for(size_t i = 0; MODEL_IDS && i < k; i++) {
        const char *s = json_object_get_string(json_object_array_get_idx(arr, (int)i));
        if(s) MODEL_IDS[NMODEL_IDS++] = xstrdup(s);
      }
    }
    json_object_put(r);
  }
  while(idx < NMODEL_IDS) {
    const char *m = MODEL_IDS[idx++];
    if(!strncmp(m, text, n)) return xstrdup(m);
  }
  return 0;
}

static char **SESSION_IDS = 0;
static int NSESSION_IDS = 0;

static char *session_generator(const char *text, int state) {
  static int idx;
  size_t n = strlen(text);
  if(!state) {
    idx = 0;
    free_names(&SESSION_IDS, &NSESSION_IDS);
    json_object *r = op_call("session_ids", 0);
    json_object *arr = G(r, "ids");
    if(arr && json_object_get_type(arr) == json_type_array && json_object_array_length(arr)) {
      size_t k = json_object_array_length(arr);
      SESSION_IDS = calloc(k, sizeof *SESSION_IDS);
      for(size_t i = 0; SESSION_IDS && i < k; i++) {
        const char *s = json_object_get_string(json_object_array_get_idx(arr, (int)i));
        if(s) SESSION_IDS[NSESSION_IDS++] = xstrdup(s);
      }
    }
    json_object_put(r);
  }
  while(idx < NSESSION_IDS) {
    const char *s = SESSION_IDS[idx++];
    if(!strncmp(s, text, n)) return xstrdup(s);
  }
  return 0;
}

/* Word lists for argument completion. */
static const char *const WORDS_REFRESH[] = { "all", "tools", "mcp", "skills", "plugins", 0 };
static const char *const WORDS_PLUGINS[] = { "disable", "enable", 0 };
static const char *const WORDS_CONFIG[] = { "show", "path", "schema", "init", 0 };
static const char *const WORDS_REASONING[] = { "minimal", "low", "medium", "high", 0 };
static const char *const WORDS_API_KEY[] = { "null", "none", "off", "-", 0 };
static const char *const WORDS_ON_OFF[] = { "on", "off", "true", "false", 0 };
static const char *const *WORD_LIST = 0;

static char *word_generator(const char *text, int state) {
  static int idx;
  size_t n = strlen(text);
  if(!state) idx = 0;
  while(WORD_LIST && WORD_LIST[idx]) {
    const char *w = WORD_LIST[idx++];
    if(!strncmp(w, text, n)) return xstrdup(w);
  }
  return 0;
}

static const char *const *arg_words(const char *cmd) {
  if(!strcmp(cmd, "refresh")) return WORDS_REFRESH;
  if(!strcmp(cmd, "plugins")) return WORDS_PLUGINS;
  if(!strcmp(cmd, "config")) return WORDS_CONFIG;
  if(!strcmp(cmd, "reasoning") || !strcmp(cmd, "reasoning_effort")) return WORDS_REASONING;
  if(!strcmp(cmd, "api_key")) return WORDS_API_KEY;
  if(!strcmp(cmd, "verbose") || !strcmp(cmd, "stream")) return WORDS_ON_OFF;
  return 0;
}

static int builtin_command(const char *cmd) {
  for(int i = 0; CMDS[i].name; i++) if(!strcmp(CMDS[i].name, cmd)) return 1;
  return 0;
}

static char **command_completion(const char *text, int start, int end) {
  (void)end;
  rl_attempted_completion_over = 0;
  if(start == 0 && text[0] == '/') {
    rl_attempted_completion_over = 1;
    return rl_completion_matches(text, command_generator);
  }
  if(start <= 0 || rl_line_buffer[0] != '/') return 0;
  size_t ce = 1;
  while(rl_line_buffer[ce] && rl_line_buffer[ce] != ' ') ce++;
  if((size_t)start <= ce) return 0;
  char cmd[64];
  if(ce - 1 >= sizeof cmd) return 0;
  memcpy(cmd, rl_line_buffer + 1, ce - 1);
  cmd[ce - 1] = 0;
  int known = builtin_command(cmd);
  int first_arg = 1;
  for(size_t i = ce; i < (size_t)start; i++) if(rl_line_buffer[i] != ' ') first_arg = 0;
  if(!strcmp(cmd, "export")) return 0; /* keep readline filename completion */
  if(known) rl_attempted_completion_over = 1;
  if(!known || !first_arg) return 0;
  if(!strcmp(cmd, "model")) return rl_completion_matches(text, model_generator);
  if(!strcmp(cmd, "resume")) return rl_completion_matches(text, session_generator);
  const char *const *words = arg_words(cmd);
  if(!words) return 0;
  WORD_LIST = words;
  return rl_completion_matches(text, word_generator);
}

static int is_cmd(const char *l, const char *name) {
  size_t n = strlen(name);
  return !strncmp(l, name, n) && (l[n] == 0 || l[n] == ' ');
}

static char *arg_of(const char *l, size_t n) {
  char *v = (char *)l + n;
  while(*v == ' ') v++;
  return v;
}

static void marker_str(char *mk, size_t n, int rc, int timed_out, int interrupted, int timeout) {
  if(timed_out) snprintf(mk, n, "[exit 124: still running after %ds, so it was killed]", timeout);
  else if(interrupted) snprintf(mk, n, "[exit 130: interrupted, so it was killed]");
  else snprintf(mk, n, "[exit %d]", rc);
}

static int cmd_help(char *l) {
  (void)l;
  print_help_text();
  return 0;
}

static int cmd_quit(char *l) {
  (void)l;
  QUIT = 1;
  return 0;
}

static int cmd_new(char *l) {
  char *v = arg_of(l, 4);
  json_object *r = op_call_one("new", "name", v);
  json_object_put(r);
  puts("New session started.");
  return 0;
}

static int cmd_clear(char *l) {
  (void)l;
  json_object *r = op_call("clear", 0);
  json_object_put(r);
  puts("Session cleared.");
  return 0;
}

static void print_tail_block(FILE *f, const char *label, const char *text, int max_lines, size_t max_chars) {
  if(!text || !*text) return;
  size_t len = strlen(text);
  while(len && (text[len - 1] == '\n' || text[len - 1] == '\r')) len--;
  if(!len) return;
  size_t start = len;
  int lines = 0;
  while(start > 0 && lines < max_lines) {
    size_t e = start;
    while(e > 0 && (text[e - 1] == '\n' || text[e - 1] == '\r')) e--;
    if(e == 0) { start = 0; break; }
    size_t p = e;
    while(p > 0 && text[p - 1] != '\n') p--;
    start = p;
    lines++;
  }
  if(len - start > max_chars) start = len - max_chars;
  fprintf(f, "%s:\n", label);
  if(start > 0) fputs("...\n", f);
  fwrite(text + start, 1, len - start, f);
  fputc('\n', f);
}

static void print_session_summary(FILE *f, json_object *si) {
  const char *sid = GS(si, "session_id");
  const char *name = GS(si, "name");
  const char *lu = GS(si, "last_user");
  const char *la = GS(si, "last_assistant");
  if(!lu || !*lu) lu = 0;
  if(!la || !*la) la = 0;
  if(name && *name) fprintf(f, "session: %s (%s)\n", sid ? sid : "", name);
  else fprintf(f, "session: %s\n", sid ? sid : "");
  if(!lu && !la) {
    fputs("(no conversation yet)\n", f);
    return;
  }
  if(lu) print_tail_block(f, "last user", lu, 3, 800);
  if(la) print_tail_block(f, "last assistant", la, 5, 1200);
}

static int cmd_resume(char *l) {
  char *v = arg_of(l, 7);
  json_object *r = *v ? op_call_one("resume", "id", v) : op_call("resume", 0);
  json_object *sessions = G(r, "sessions");
  if(sessions && json_object_get_type(sessions) == json_type_array) {
    size_t n = json_object_array_length(sessions);
    if(!n) puts("(no sessions)");
    for(size_t i = 0; i < n; i++) {
      json_object *row = json_object_array_get_idx(sessions, (int)i);
      printf("%s\t%s\t%s\t%d messages\t%s\n", GS(row, "date"), GS(row, "id"),
             GS(row, "name"), GN(row, "messages", 0), GS(row, "summary"));
    }
  } else if(GB(r, "resumed", 0)) {
    puts("Session resumed.");
    json_object *si = op_call("session_info", 0);
    print_session_summary(stdout, si);
    json_object_put(si);
  } else {
    printf("no session: %s\n", v);
  }
  json_object_put(r);
  return 0;
}

static int cmd_fork(char *l) {
  char *v = arg_of(l, 5);
  json_object *r = op_call_one("fork", "name", v);
  const char *sid = GS(r, "session_id");
  printf("Forked session: %s\n", sid ? sid : "");
  json_object_put(r);
  return 0;
}

static int cmd_export(char *l) {
  char *v = arg_of(l, 7);
  const char *path = *v ? v : "soloua-session.html";
  json_object *r = op_call_one("export", "path", path);
  if(GB(r, "ok", 0)) printf("exported to %s\n", path);
  else printf("export failed: %s\n", path);
  json_object_put(r);
  return 0;
}

static int cmd_usage(char *l) {
  (void)l;
  json_object *r = op_call("usage", 0);
  if(GB(r, "none", 0)) puts("usage: no requests yet");
  else {
    printf("requests = %lld\n", jll(r, "requests"));
    printf("prompt_tokens = %lld\n", jll(r, "prompt_tokens"));
    printf("completion_tokens = %lld\n", jll(r, "completion_tokens"));
    printf("total_tokens = %lld\n", jll(r, "total_tokens"));
    printf("cached_tokens = %lld\n", jll(r, "cached_tokens"));
  }
  json_object_put(r);
  return 0;
}

static int cmd_skills(char *l) {
  (void)l;
  json_object *r = op_call("skills", 0);
  json_object *arr = G(r, "skills");
  size_t n = arr && json_object_get_type(arr) == json_type_array ? json_object_array_length(arr) : 0;
  if(!n) puts("(no skills)");
  for(size_t i = 0; i < n; i++) {
    json_object *s = json_object_array_get_idx(arr, (int)i);
    printf("%s\t%s\t%s\n", GS(s, "name"), GS(s, "desc"), GS(s, "path"));
  }
  json_object_put(r);
  return 0;
}

static int cmd_mcp(char *l) {
  (void)l;
  json_object *r = op_call("mcp", 0);
  json_object *arr = G(r, "servers");
  size_t n = arr && json_object_get_type(arr) == json_type_array ? json_object_array_length(arr) : 0;
  if(!n) puts("(no MCP servers configured)");
  for(size_t i = 0; i < n; i++) {
    json_object *s = json_object_array_get_idx(arr, (int)i);
    const char *name = GS(s, "name"), *target = GS(s, "target");
    printf("%s\t%s\t%d tools%s\n", name ? name : "", target ? target : "", GN(s, "tools", 0),
           GB(s, "failed", 0) ? " (failed)" : "");
    json_object *tl = G(s, "tool_list");
    size_t k = tl && json_object_get_type(tl) == json_type_array ? json_object_array_length(tl) : 0;
    for(size_t j = 0; j < k; j++) {
      json_object *t = json_object_array_get_idx(tl, (int)j);
      const char *tn = GS(t, "name"), *orig = GS(t, "orig");
      printf("  %s -> %s\n", tn ? tn : "", orig ? orig : "");
    }
  }
  json_object_put(r);
  return 0;
}

static void print_plugin_list(json_object *r) {
  json_object *arr = G(r, "plugins");
  size_t n = arr && json_object_get_type(arr) == json_type_array ? json_object_array_length(arr) : 0;
  if(!n) {
    puts("(no plugins)");
    return;
  }
  for(size_t i = 0; i < n; i++) {
    json_object *p = json_object_array_get_idx(arr, (int)i);
    const char *err = GS(p, "error");
    if(err) {
      printf("%s\tERROR: %s\t%s\n", GS(p, "name"), err, GS(p, "path"));
      continue;
    }
    printf("%s\t%s\t%s\t%s%s%s\n", GS(p, "label"), GS(p, "hooks"), GS(p, "desc"), GS(p, "path"),
           GB(p, "fail_closed", 0) ? "\tfail_closed" : "",
           GB(p, "disabled", 0) ? "\tdisabled" : "");
  }
}

static int cmd_plugins(char *l) {
  char *v = arg_of(l, 8);
  if(!*v) {
    json_object *r = op_call("plugins", 0);
    print_plugin_list(r);
    json_object_put(r);
    return 0;
  }
  int enabled;
  size_t n;
  if(is_cmd(v, "disable")) { enabled = 0; n = 7; }
  else if(is_cmd(v, "enable")) { enabled = 1; n = 6; }
  else {
    puts("usage: /plugins [disable|enable <name>]");
    return 0;
  }
  char *name = arg_of(v, n);
  if(!*name) {
    puts("usage: /plugins [disable|enable <name>]");
    return 0;
  }
  json_object *a = json_object_new_object();
  A(a, "action", S(enabled ? "enable" : "disable"));
  A(a, "name", S(name));
  const char *js = json_object_to_json_string_ext(a, JSON_C_TO_STRING_PLAIN);
  char *arg = xstrdup(js ? js : "{}");
  json_object_put(a);
  json_object *r = op_call("plugins", arg);
  free(arg);
  if(!GB(r, "ok", 0)) {
    printf("%s\n", GS(r, "error") ? GS(r, "error") : "plugin update failed");
    json_object_put(r);
    return 1;
  }
  printf("%s plugin \"%s\"\n", enabled ? "enabled" : "disabled", name);
  json_object_put(r);
  return 0;
}

static int cmd_refresh(char *l) {
  char *v = arg_of(l, 8);
  const char *what = *v ? v : "all";
  if(strcmp(what, "all") && strcmp(what, "tools") && strcmp(what, "mcp") &&
     strcmp(what, "skills") && strcmp(what, "plugins")) {
    puts("usage: /refresh [all|tools|mcp|skills|plugins]");
    return 0;
  }
  json_object *r = op_call_one("refresh", "what", what);
  if(G(r, "tools")) {
    int n = GN(r, "tools", 0);
    printf("refreshed tools: %d custom tool%s\n", n, n == 1 ? "" : "s");
  }
  if(G(r, "mcp")) {
    int n = GN(r, "mcp", 0);
    printf("refreshed mcp: %d tool%s\n", n, n == 1 ? "" : "s");
  }
  if(G(r, "skills")) {
    int n = GN(r, "skills", 0);
    printf("refreshed skills: %d skill%s\n", n, n == 1 ? "" : "s");
  }
  if(G(r, "plugins")) {
    int n = GN(r, "plugins", 0);
    printf("refreshed plugins: %d plugin%s\n", n, n == 1 ? "" : "s");
  }
  json_object_put(r);
  return 0;
}

static int cmd_compact(char *l) {
  (void)l;
  json_object *r = op_call("compact", 0);
  if(!GB(r, "compacted", 0)) puts("Nothing to compact.");
  json_object_put(r);
  return 0;
}

static int cmd_context(char *l) {
  (void)l;
  json_object *r = op_call("context", 0);
  json_object *co = G(r, "compaction");
  printf("context_window = %lld (%s)\n", jll(r, "window"),
         GS(r, "source") ? GS(r, "source") : "default");
  printf("reserve_tokens = %lld\n", jll(r, "reserve_tokens"));
  printf("cut_at = %g\n", GD(r, "cut_at", 0));
  printf("estimated tokens = %lld / band %lld (room %lld)\n",
         jll(r, "estimated"), jll(r, "band"), jll(r, "room"));
  if(co && json_object_get_type(co) == json_type_object) {
    printf("compaction = summary kept from #%d, tokens_before %d\n",
           GN(co, "first_kept_index", 0), GN(co, "tokens_before", 0));
  } else puts("compaction = none");
  json_object_put(r);
  return 0;
}

static int cmd_config(char *l) {
  char *v = arg_of(l, 7);
  const char *act = "show";
  if(*v && (!strcmp(v, "show") || !strcmp(v, "path") || !strcmp(v, "schema") || !strcmp(v, "init"))) act = v;
  else if(*v) { config_usage(stdout); return 0; }
  json_object *r = op_call_one("config", "action", act);
  const char *text = GS(r, "text");
  if(text) fputs(text, stdout);
  else config_usage(stdout);
  json_object_put(r);
  return 0;
}

static int cmd_models(char *l) {
  (void)l;
  json_object *r = op_call("models", 0);
  json_object *arr = G(r, "models");
  if(arr && json_object_get_type(arr) == json_type_array) {
    size_t n = json_object_array_length(arr);
    if(!n) puts("(no models)");
    for(size_t i = 0; i < n; i++) {
      const char *s = json_object_get_string(json_object_array_get_idx(arr, (int)i));
      if(s) puts(s);
    }
  }
  json_object_put(r);
  return 0;
}

static int cmd_name(char *l) {
  char *v = arg_of(l, 5);
  json_object *r = *v ? op_call_one("name", "set", v) : op_call("name", 0);
  if(*v) printf("name = %s\n", v);
  else {
    const char *s = GS(r, "name");
    puts(s && *s ? s : "unset");
  }
  json_object_put(r);
  return 0;
}

static int cmd_model(char *l) {
  char *v = arg_of(l, 6);
  json_object *r = *v ? op_call_one("model", "set", v) : op_call("model", 0);
  const char *s = GS(r, "model");
  if(*v) printf("model = %s\n", s ? s : "");
  else puts(s && *s ? s : "unset");
  json_object_put(r);
  return 0;
}

static int cmd_reasoning(char *l) {
  char *v = arg_of(l, is_cmd(l, "/reasoning") ? 10 : 17);
  json_object *r = *v ? op_call_one("reasoning", "set", v) : op_call("reasoning", 0);
  const char *s = GS(r, "reasoning");
  if(*v) printf("reasoning_effort = %s\n", s ? s : "");
  else puts(s && *s ? s : "unset");
  json_object_put(r);
  return 0;
}

static int cmd_verbose(char *l) {
  char *v = arg_of(l, 8);
  json_object *r = *v ? op_call_one("verbose", "set", v) : op_call("verbose", 0);
  const char *err = GS(r, "error");
  if(err) {
    fprintf(stderr, "soloua: /verbose: %s\n", err);
    json_object_put(r);
    return 0;
  }
  R_VERBOSE = GB(r, "verbose", 0);
  printf("verbose = %s\n", R_VERBOSE ? "true" : "false");
  json_object_put(r);
  return 0;
}

static int cmd_stream(char *l) {
  char *v = arg_of(l, 7);
  json_object *r = *v ? op_call_one("stream", "set", v) : op_call("stream", 0);
  const char *err = GS(r, "error");
  if(err) {
    fprintf(stderr, "soloua: /stream: %s\n", err);
    json_object_put(r);
    return 0;
  }
  printf("stream = %s\n", GB(r, "stream", 0) ? "true" : "false");
  json_object_put(r);
  return 0;
}

static int cmd_temperature(char *l) {
  char *v = arg_of(l, 12);
  json_object *r = *v ? op_call_one("temperature", "set", v) : op_call("temperature", 0);
  const char *err = GS(r, "error");
  if(err) {
    fprintf(stderr, "soloua: /temperature: %s\n", err);
    json_object_put(r);
    return 0;
  }
  if(*v) printf("temperature = %g\n", GD(r, "temperature", 0));
  else printf("%g\n", GD(r, "temperature", 0));
  json_object_put(r);
  return 0;
}

static int cmd_api_key(char *l) {
  char *v = arg_of(l, 8);
  json_object *r;
  if(*v && (!strcmp(v, "null") || !strcmp(v, "none") || !strcmp(v, "off") || !strcmp(v, "-"))) {
    json_object *a = json_object_new_object();
    int b = 1;
    const char *js;
    char *arg;
    A(a, "clear", B(b));
    js = json_object_to_json_string_ext(a, JSON_C_TO_STRING_PLAIN);
    arg = xstrdup(js ? js : "{}");
    json_object_put(a);
    r = op_call("api_key", arg);
    free(arg);
  } else r = *v ? op_call_one("api_key", "set", v) : op_call("api_key", 0);
  if(GB(r, "set", 0)) printf("api_key = set, %d chars\n", GN(r, "length", 0));
  else puts("api_key = unset");
  json_object_put(r);
  return 0;
}

static int cmd_endpoint(char *l) {
  char *v = arg_of(l, 9);
  json_object *r = *v ? op_call_one("endpoint", "set", v) : op_call("endpoint", 0);
  const char *s = GS(r, "endpoint");
  printf("endpoint = %s\n", s ? s : "");
  json_object_put(r);
  return 0;
}

static int cmd_bang(char *l) {
  char *v = l + 1;
  while(*v == ' ') v++;
  json_object *r = op_call_one("shell", "command", v);
  const char *out = GS(r, "output");
  int rc = GN(r, "exit_code", 0);
  char mk[96];
  printf("%s--- $ %s%s\n", CLR ? YEL : "", v, CLR ? OF : "");
  if(out && *out) printf("%s\n", out);
  marker_str(mk, sizeof mk, rc, GB(r, "timed_out", 0), GB(r, "interrupted", 0), GN(r, "timeout", 0));
  printf("%s%s%s\n", CLR ? GRY : "", mk, CLR ? OF : "");
  json_object_put(r);
  return rc;
}

static const CMD *find_command(const char *l) {
  if(!l || *l != '/') return 0;
  const char *name = l + 1;
  const char *sp = strchr(name, ' ');
  size_t n = sp ? (size_t)(sp - name) : strlen(name);
  for(int i = 0; CMDS[i].name; i++)
    if(strlen(CMDS[i].name) == n && !strncmp(CMDS[i].name, name, n)) return &CMDS[i];
  return 0;
}

static int run_dynamic_command(char *l) {
  json_object *r = op_call_one("expand", "line", l + 1);
  const char *prompt = GS(r, "prompt");
  if(prompt) {
    char *p = xstrdup(prompt);
    json_object_put(r);
    int rc = soloua_send(CAS, p);
    free(p);
    return rc;
  }
  json_object_put(r);
  printf("unknown command: %s\n", l);
  return 0;
}

static int command(char *l) {
  if(*l == '!') return cmd_bang(l);
  if(*l == '/') {
    const CMD *c = find_command(l);
    if(c) return c->fn(l);
    return run_dynamic_command(l);
  }
  return 0;
}

static int dispatch(const char *l) {
  char *cl;
  int rc;
  if(*l != '/' && *l != '!') return soloua_send(CAS, l);
  cl = xstrdup(l);
  rtrim(cl);
  rc = command(cl);
  free(cl);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */

typedef struct {
  int one;
  int resume_flag;
  const char *prompt;
  const char *config_path;
  const char *config_cmd;
} CLI;

static int is_config_cmd(const char *s) {
  return !strcmp(s, "path") || !strcmp(s, "schema") ||
         !strcmp(s, "show") || !strcmp(s, "init");
}

/* Parses arguments and handles immediate -h/-V exits.
   Returns -1 to continue startup, otherwise the process exit code. */
static int parse_cli(int argc, char **argv, CLI *cli) {
  const char *prompt = 0, *config_path = 0, *config_cmd = 0;
  int resume_flag = 0, opt;
  static const struct option lopts[] = {
    {"prompt", required_argument, 0, 'p'},
    {"resume", no_argument, 0, 'r'},
    {"config", required_argument, 0, 'c'},
    {"config-info", required_argument, 0, 'C'},
    {"help", no_argument, 0, 'h'},
    {"version", no_argument, 0, 'V'},
    {0, 0, 0, 0}
  };
  while((opt = getopt_long(argc, argv, "p:rc:C:hV", lopts, 0)) != -1) {
    switch(opt) {
      case 'p': prompt = optarg; break;
      case 'r': resume_flag = 1; break;
      case 'c': config_path = optarg; break;
      case 'C': config_cmd = optarg; break;
      case 'h': print_usage(); return 0;
      case 'V': printf("soloua %s\n", SOLOUA_VERSION); return 0;
      default:
        fputs("Try 'soloua --help' for usage.\n", stderr);
        return 2;
    }
  }
  if(config_path && !*config_path) {
    fputs("soloua: -c/--config requires a non-empty path\n", stderr);
    return 2;
  }
  if(optind < argc) {
    fprintf(stderr, "soloua: unexpected argument: %s\n", argv[optind]);
    fputs("Use -p/--prompt to pass a task, or --help for usage.\n", stderr);
    return 2;
  }
  if(config_cmd) {
    if(prompt || resume_flag) {
      fputs("soloua: --config-info cannot be combined with --prompt or --resume\n", stderr);
      return 2;
    }
    if(!*config_cmd || !is_config_cmd(config_cmd)) {
      config_usage(stderr);
      return 2;
    }
  }
  if(prompt) {
    const char *q = prompt;
    while(*q && isspace((unsigned char)*q)) q++;
    if(!*q) {
      fputs("soloua: -p/--prompt requires a non-empty task\n", stderr);
      return 2;
    }
  }
  cli->one = prompt != 0;
  cli->resume_flag = resume_flag;
  cli->prompt = prompt;
  cli->config_path = config_path;
  cli->config_cmd = config_cmd;
  return -1;
}

static void print_config_text(const char *action) {
  json_object *r = op_call_one("config", "action", action);
  const char *text = GS(r, "text");
  if(text) fputs(text, stdout);
  json_object_put(r);
}

static char *path_parent(const char *path) {
  if(!path || !*path) return 0;
  char *d = xstrdup(path);
  char *slash = strrchr(d, '/');
  if(!slash) { free(d); return 0; }
  if(slash == d) slash[1] = 0;
  else *slash = 0;
  return d;
}

static void mkdir_parents(const char *dir) {
  if(!dir || !*dir) return;
  char *p = xstrdup(dir);
  for(char *q = p + (p[0] == '/' ? 1 : 0); *q; q++) {
    if(*q != '/') continue;
    *q = 0;
    if(*p) mkdir(p, 0700);
    *q = '/';
  }
  mkdir(p, 0700);
  free(p);
}

static void history_prepare(void) {
  if(!HISTORY_FILE || !*HISTORY_FILE) return;
  char *dir = path_parent(HISTORY_FILE);
  if(dir) {
    mkdir_parents(dir);
    free(dir);
  }
  int fd = open(HISTORY_FILE, O_WRONLY | O_CREAT | O_APPEND, 0600);
  if(fd >= 0) close(fd);
  chmod(HISTORY_FILE, 0600);
}

static void history_load(void) {
  if(!HISTORY_FILE || !*HISTORY_FILE) return;
  history_prepare();
  read_history(HISTORY_FILE);
  stifle_history(HISTORY_MAX);
}

static void history_save(void) {
  if(!HISTORY_FILE || !*HISTORY_FILE) return;
  history_prepare();
  write_history(HISTORY_FILE);
  chmod(HISTORY_FILE, 0600);
}

static void repl_loop(void) {
  char pb[64], *ln, *ac, *nx;
  while(!QUIT) {
    snprintf(pb, sizeof pb, "\001%s\002> \001%s\002", CLR ? BLD : "", CLR ? OF : "");
    STOP = 0;
    if(!(ln = readline(pb))) { puts(""); break; }
    STOP = 0;
    ac = ln;
    for(;;) {
      size_t l = strlen(ac);
      if(!l || ac[l - 1] != '\\') break;
      ac[l - 1] = 0;
      if(!(nx = readline("... ")) || STOP) {
        STOP = 0;
        free(ac);
        ac = 0;
        if(nx) free(nx);
        break;
      }
      size_t nl = strlen(nx);
      ac = xrealloc(ac, l + nl + 1);
      ac[l - 1] = '\n';
      memcpy(ac + l, nx, nl + 1);
      free(nx);
    }
    if(!ac || STOP || !*ac) continue;
    if(*ac != ' ') add_history(ac);
    (void)dispatch(ac);
    free(ac);
  }
}

int main(int argc, char **argv) {
  if(argc >= 2 && !strcmp(argv[1], "--plugin-worker"))
    return soloua_plugin_worker(argc, argv);
  setvbuf(stdout, 0, _IOLBF, 0);
  CLI cli;
  memset(&cli, 0, sizeof cli);
  int rc = parse_cli(argc, argv, &cli);
  if(rc != -1) return rc;
  soloua_options opt;
  memset(&opt, 0, sizeof opt);
  opt.size = sizeof opt;
  opt.config_file = cli.config_path;
  opt.on_event = handle_event;
  char *err = 0;
  CAS = soloua_open(&opt, &err);
  if(!CAS) {
    fprintf(stderr, "soloua: %s\n", err ? err : "failed to open engine");
    soloua_free(err);
    return 1;
  }
  json_object *st = status_op();
  if(cli.config_cmd) {
    print_config_text(cli.config_cmd);
    json_object_put(st);
    close_engine();
    return 0;
  }
  const char *cfgdir = GS(st, "config_dir");
  if(!cli.one && cfgdir && *cfgdir) {
    BUF hb; bg(&hb);
    bf(&hb, "%s/history", cfgdir);
    HISTORY_FILE = hb.p;
  }
  const char *sess_file = GS(st, "session_file");
  signal(SIGINT, onint);
  signal(SIGPIPE, SIG_IGN);
  rl_signal_event_hook = ci_hook;
  rl_attempted_completion_function = command_completion;
  rc = soloua_start(CAS, cli.resume_flag);
  if(rc != 0) {
    if(rc == 1) fprintf(stderr, "soloua: no current session to resume: %s\n",
                        (sess_file && *sess_file) ? sess_file : ".soloua_sess.json");
    else fprintf(stderr, "soloua: failed to resume session: %s\n",
                 (sess_file && *sess_file) ? sess_file : ".soloua_sess.json");
    json_object_put(st);
    close_engine();
    return 1;
  }
  char *task = xstrdup(cli.prompt ? cli.prompt : "");
  TTY = isatty(1);
  if(!TTY || GB(st, "no_color", 0)) CLR = 0;
  FILE *BN = cli.one ? stderr : stdout;
  fprintf(BN, "%sAgent Soloua ready%s%s [%s | %s | %s]%s\n", CLR ? BLD : "", CLR ? OF : "",
          CLR ? GRY : "", GS(st, "endpoint"), GS(st, "model"), GS(st, "reasoning"), CLR ? OF : "");
  if(cli.resume_flag) {
    fprintf(BN, "Session resumed.\n");
    json_object *si = op_call("session_info", 0);
    print_session_summary(BN, si);
    json_object_put(si);
  }
  if(!cli.one) {
    char *gcmd = greeting_commands();
    fprintf(BN, "%s%s%s\n", CLR ? GRY : "", gcmd, CLR ? OF : "");
    free(gcmd);
    fprintf(BN, "%s  !cmd   run a shell command directly%s\n", CLR ? GRY : "", CLR ? OF : "");
    fprintf(BN, "%sAnything else is sent to the agent as a task.%s\n", CLR ? GRY : "", CLR ? OF : "");
    fflush(BN);
  }
  json_object_put(st);
  if(cli.one) {
    STOP = 0;
    rc = dispatch(task);
    free(task);
    status_free();
    close_engine();
    return rc;
  }
  free(task);
  history_load();
  repl_loop();
  history_save();
  free(HISTORY_FILE);
  HISTORY_FILE = 0;
  status_free();
  free_names(&GC_NAMES, &NGC_NAMES);
  free_names(&GS_NAMES, &NGS_NAMES);
  free_names(&MODEL_IDS, &NMODEL_IDS);
  free_names(&SESSION_IDS, &NSESSION_IDS);
  close_engine();
  return 0;
}

