/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "soloua.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <limits.h>
#include <strings.h>

#define DEFAULT_CONTEXT_WINDOW 128000L
#define TRIGGER_MARGIN_FRACTION 0.02
#define MAX_FILE_BYTES (64 * 1024)
#define MAX_LEDGER_LINES 60
#define MAX_ACTION_LINES 30
#define MAX_ACTION_CHARS 200
#define MAX_PROMPT_CHARS 4000
#define MAX_RECALL_CHARS 16000
#define DEFAULT_RECALL_CHARS 8000
#define MAX_RECALL_RESULTS 20
#define RECALL_TOOL_TOKENS 100
#define MAX_TAIL_TOKENS 25000
#define OVERSIZED_TAIL_FACTOR 2.5
#define STABLE_CONSOLIDATE_AT 0.5

/* CFG_CONTEXT_WINDOW / CFG_RESERVE_TOKENS / CFG_CUT_AT come from the engine context. */
static long RESOLVED_WINDOW = 0;
static int RESOLVED_SOURCE = 0; /* 1 config/env, 2 api, 3 default */
static char *RESOLVED_KEY = 0;

static json_object *valid_compaction(void);
static long estimate_current_request(void);

/* ------------------------------------------------------------------------- */
/* Model context window resolution                                           */

static long json_pos_long(json_object *o, const char *k) {
  if(!o || json_object_get_type(o) != json_type_object) return 0;
  json_object *v = G(o, k);
  if(!v) return 0;
  if(json_object_get_type(v) == json_type_int) {
    long long x = json_object_get_int64(v);
    return x > 0 && x < 100000000LL ? (long)x : 0;
  }
  if(json_object_get_type(v) == json_type_double) {
    double d = json_object_get_double(v);
    return d > 0 && d < 100000000.0 ? (long)d : 0;
  }
  return 0;
}

static long extract_model_context(json_object *item) {
  static const char *keys[] = {
    "context_length", "context_window", "max_context_length", "max_model_len", "context_size", NULL
  };
  for(int i = 0; keys[i]; i++) {
    long n = json_pos_long(item, keys[i]);
    if(n > 0) return n;
  }
  json_object *tp = G(item, "top_provider");
  if(tp && json_object_get_type(tp) == json_type_object) {
    long n = json_pos_long(tp, "context_length");
    if(n > 0) return n;
  }
  return 0;
}

static long resolve_context_window(int *source) {
  if(CFG_CONTEXT_WINDOW > 0) {
    if(source) *source = 1;
    return CFG_CONTEXT_WINDOW;
  }
  const char *ep = provider_endpoint();
  const char *mid = provider_model_id();
  BUF kb; bg(&kb);
  bs(&kb, ep ? ep : "");
  ba(&kb, "\n", 1);
  bs(&kb, mid ? mid : "");
  const char *key = kb.p ? kb.p : "";
  if(RESOLVED_WINDOW > 0 && RESOLVED_KEY && !strcmp(RESOLVED_KEY, key)) {
    if(source) *source = RESOLVED_SOURCE;
    long w = RESOLVED_WINDOW;
    bfree(&kb);
    return w;
  }
  free(RESOLVED_KEY);
  RESOLVED_KEY = xstrdup(key);
  bfree(&kb);
  long found = 0;
  json_object *r = provider_get("/models");
  if(provider_check(r, "GET", "/models")) {
    const char *content = GS(r, "content");
    json_object *root = content && *content ? json_tokener_parse(content) : 0;
    json_object *arr = root ? G(root, "data") : 0;
    if(arr && json_object_get_type(arr) == json_type_array && mid && *mid) {
      for(size_t i = 0; i < json_object_array_length(arr); i++) {
        json_object *item = json_object_array_get_idx(arr, (int)i);
        const char *id = item ? GS(item, "id") : 0;
        if(id && !strcmp(id, mid)) { found = extract_model_context(item); break; }
      }
    }
    if(root) json_object_put(root);
  }
  if(r) json_object_put(r);
  if(found > 0) { RESOLVED_WINDOW = found; RESOLVED_SOURCE = 2; }
  else { RESOLVED_WINDOW = DEFAULT_CONTEXT_WINDOW; RESOLVED_SOURCE = 3; }
  if(source) *source = RESOLVED_SOURCE;
  return RESOLVED_WINDOW;
}

void tuck_reset_cache(void) {
  free(RESOLVED_KEY);
  RESOLVED_KEY = 0;
  RESOLVED_WINDOW = 0;
  RESOLVED_SOURCE = 0;
}

/* ------------------------------------------------------------------------- */
/* Session compaction state                                                  */

static json_object *valid_compaction(void) {
  if(!SSN) return 0;
  json_object *co = G(SSN, "compaction");
  if(!co || json_object_get_type(co) != json_type_object) return 0;
  json_object *ms = G(SSN, "messages");
  if(!ms || json_object_get_type(ms) != json_type_array) return 0;
  size_t len = json_object_array_length(ms);
  const char *sum = GS(co, "summary");
  json_object *fi = G(co, "first_kept_index");
  if(!sum || !*sum || !fi || json_object_get_type(fi) != json_type_int) return 0;
  int idx = json_object_get_int(fi);
  if(idx < 1 || (size_t)idx > len) return 0;
  return co;
}

int tuck_has_compaction(void) { return valid_compaction() != 0; }

void tuck_init(void) {
  tuck_reset_cache();
  if(SSN && G(SSN, "compaction") && !valid_compaction()) {
    json_object_object_del(SSN, "compaction");
  }
}

json_object *tuck_request_messages(void) {
  json_object *ms = SSN ? G(SSN, "messages") : 0;
  json_object *co = valid_compaction();
  if(!ms || json_object_get_type(ms) != json_type_array || !co) return 0;
  size_t len = json_object_array_length(ms);
  int fi = GN(co, "first_kept_index", -1);
  const char *sum = GS(co, "summary");
  if(fi < 1 || (size_t)fi > len || !sum) return 0;
  json_object *out = json_object_new_array();
  json_object_array_add(out, json_object_get(json_object_array_get_idx(ms, 0)));
  json_object *sm = json_object_new_object();
  A(sm, "role", S("user"));
  A(sm, "content", S(sum));
  json_object_array_add(out, sm);
  for(size_t i = (size_t)fi; i < len; i++)
    json_object_array_add(out, json_object_get(json_object_array_get_idx(ms, (int)i)));
  return out;
}

/* ------------------------------------------------------------------------- */
/* Token estimation                                                          */

static long tok_chars(const char *s) { return s ? (long)((strlen(s) + 3) / 4) : 0; }

static long msg_tokens(json_object *m) {
  if(!m || json_object_get_type(m) != json_type_object) return 0;
  long t = 4;
  t += tok_chars(GS(m, "role"));
  t += tok_chars(GS(m, "content"));
  t += tok_chars(GS(m, "reasoning"));
  t += tok_chars(GS(m, "reasoning_content"));
  t += tok_chars(GS(m, "tool_call_id"));
  json_object *tc = G(m, "tool_calls");
  if(tc) {
    const char *js = json_object_to_json_string_ext(tc, JSON_C_TO_STRING_PLAIN);
    t += tok_chars(js);
  }
  json_object *imgs = G(m, "images");
  if(imgs && json_object_get_type(imgs) == json_type_array)
    t += (long)json_object_array_length(imgs) * 1500;
  return t;
}

static long estimate_msgs_range(json_object *ms, size_t from, size_t to) {
  long t = 0;
  if(!ms || json_object_get_type(ms) != json_type_array) return 0;
  size_t len = json_object_array_length(ms);
  if(to > len) to = len;
  for(size_t i = from; i < to; i++) t += msg_tokens(json_object_array_get_idx(ms, (int)i));
  return t;
}

static long estimate_tools_tokens(void) {
  json_object *tools = SSN ? G(SSN, "tools") : 0;
  if(!tools) return 0;
  const char *js = json_object_to_json_string_ext(tools, JSON_C_TO_STRING_PLAIN);
  return tok_chars(js);
}

static long estimate_projection(const char *summary, size_t boundary) {
  json_object *ms = SSN ? G(SSN, "messages") : 0;
  long t = 0;
  if(ms && json_object_get_type(ms) == json_type_array && json_object_array_length(ms)) {
    t += msg_tokens(json_object_array_get_idx(ms, 0));
  }
  if(summary) {
    t += 4 + tok_chars("user") + tok_chars(summary) + RECALL_TOOL_TOKENS;
  }
  t += estimate_msgs_range(ms, boundary, json_object_array_length(ms));
  t += estimate_tools_tokens();
  return t;
}

static long estimate_current_request(void) {
  json_object *pm = tuck_request_messages();
  json_object *ms = pm ? pm : (SSN ? G(SSN, "messages") : 0);
  long t = 0;
  if(ms && json_object_get_type(ms) == json_type_array)
    t += estimate_msgs_range(ms, 0, json_object_array_length(ms));
  t += estimate_tools_tokens();
  if(pm) json_object_put(pm);
  return t;
}

static long compute_room(long window, long reserve) {
  long r = window - reserve - 1;
  return r > 0 ? r : 0;
}

static long compute_band(long room, double cut_at) {
  if(room <= 0) return 0;
  long base = (long)floor((double)room * cut_at);
  long margin = (long)ceil((double)room * TRIGGER_MARGIN_FRACTION);
  long b = room - margin;
  if(base < b) b = base;
  if(b < 0) b = 0;
  return b;
}

/* ------------------------------------------------------------------------- */
/* Deterministic summary builder                                             */

typedef struct { BUF b; size_t budget; } SB;

static void sb_add(SB *s, const char *t, size_t n) {
  if(s->b.n >= s->budget || !t || !n) return;
  size_t avail = s->budget - s->b.n;
  if(n > avail) n = avail;
  ba(&s->b, t, n);
}
static void sb_puts(SB *s, const char *t) { if(t) sb_add(s, t, strlen(t)); }
static void sb_printf(SB *s, const char *fmt, ...) PRINTF_FMT(2, 3);
static void sb_printf(SB *s, const char *fmt, ...) {
  if(s->b.n >= s->budget) return;
  char tmp[2048];
  va_list ap; va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if(n < 0) return;
  if((size_t)n < sizeof tmp) { sb_add(s, tmp, (size_t)n); return; }
  char *big = malloc((size_t)n + 1);
  if(!big) return;
  va_start(ap, fmt); vsnprintf(big, (size_t)n + 1, fmt, ap); va_end(ap);
  sb_add(s, big, (size_t)n);
  free(big);
}

static char *clip_head_tail(const char *s, size_t max) {
  size_t n = s ? strlen(s) : 0;
  if(n <= max) return xstrdup(s ? s : "");
  size_t head = max / 2;
  size_t tail = max > head + 48 ? max - head - 48 : 0;
  BUF b; bg(&b);
  ba(&b, s, head);
  bf(&b, "\n[... %zu chars omitted ...]\n", n - head - tail);
  if(tail) ba(&b, s + n - tail, tail);
  return b.p ? b.p : xstrdup("");
}

static char *flatten_clip(const char *s, size_t max) {
  BUF b; bg(&b);
  int last_space = 0;
  for(const char *p = s ? s : ""; *p && b.n < max; p++) {
    unsigned char c = (unsigned char)*p;
    if(c == '\n' || c == '\r' || c == '\t' || c == ' ') {
      if(!last_space && b.n) { ba(&b, " ", 1); last_space = 1; }
    } else { ba(&b, p, 1); last_space = 0; }
  }
  if(b.n >= max && max > 3) {
    if(!b.p) return xstrdup("");
    memcpy(b.p + max - 3, "...", 3);
    b.n = max;
    b.p[b.n] = 0;
  }
  return b.p ? b.p : xstrdup("");
}

static char *output_tail_dup(const char *s, size_t max_chars) {
  if(!s || !*s) return 0;
  typedef struct { const char *s; size_t n; } SLICE;
  SLICE lines[3];
  int n = 0;
  const char *p = s;
  while(*p) {
    const char *nl = strchr(p, '\n');
    size_t ll = nl ? (size_t)(nl - p) : strlen(p);
    size_t start = 0;
    while(start < ll && (p[start] == ' ' || p[start] == '\t')) start++;
    size_t end = ll;
    while(end > start && (p[end - 1] == '\r' || p[end - 1] == ' ' || p[end - 1] == '\t')) end--;
    if(end > start) {
      if(n == 3) { lines[0] = lines[1]; lines[1] = lines[2]; n = 2; }
      lines[n].s = p + start;
      lines[n].n = end - start;
      n++;
    }
    if(!nl) break;
    p = nl + 1;
  }
  if(!n) return 0;
  BUF b; bg(&b);
  for(int i = 0; i < n; i++) {
    if(b.n) ba(&b, "\n", 1);
    ba(&b, lines[i].s, lines[i].n);
  }
  if(b.n > max_chars) {
    size_t start = b.n - max_chars;
    BUF cut; bg(&cut);
    bs(&cut, "...");
    ba(&cut, b.p + start, max_chars);
    bfree(&b);
    return cut.p ? cut.p : xstrdup("");
  }
  return b.p ? b.p : xstrdup("");
}

static int result_is_error(const char *s) {
  if(!s) return 0;
  static const char *const prefixes[] = {
    "Could not ", "edit:", "define_tool:", "bash:", "read:", "grep:", "find:", "ls:",
    "codemode:", "Custom tool", "Script failed", "Script error:", "Script timed out",
    "Unknown tool", "error:", "tool call",
    "Path not found:", "Not a directory:", "Cannot read directory:", "Invalid regex:",
    "recall:", "No compacted history",
    "MCP error", "MCP call", "MCP tool not found", "MCP server", NULL
  };
  for(int i = 0; prefixes[i]; i++)
    if(!strncmp(s, prefixes[i], strlen(prefixes[i]))) return 1;
  if(strstr(s, "Command exited with code") || strstr(s, "Command timed out") || strstr(s, "Command interrupted")) return 1;
  return 0;
}

typedef struct { char *id; int index; int error; const char *content; } RESULT;
typedef struct { RESULT *v; size_t n, cap; } RESULTS;

static void results_build(RESULTS *rs, json_object *ms, size_t len) {
  memset(rs, 0, sizeof *rs);
  for(size_t i = 1; i < len; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    if(!role || strcmp(role, "tool")) continue;
    const char *id = GS(m, "tool_call_id");
    const char *content = GS(m, "content");
    if(rs->n == rs->cap) {
      rs->cap = rs->cap ? rs->cap * 2 : 16;
      rs->v = xrealloc(rs->v, rs->cap * sizeof *rs->v);
    }
    rs->v[rs->n].id = xstrdup(id ? id : "");
    rs->v[rs->n].index = (int)i;
    rs->v[rs->n].error = result_is_error(content);
    rs->v[rs->n].content = content;
    rs->n++;
  }
}
static void results_free(RESULTS *rs) {
  for(size_t i = 0; i < rs->n; i++) free(rs->v[i].id);
  free(rs->v);
  memset(rs, 0, sizeof *rs);
}
static RESULT *result_find(RESULTS *rs, const char *id) {
  if(!id) return 0;
  for(size_t i = 0; i < rs->n; i++) if(!strcmp(rs->v[i].id, id)) return &rs->v[i];
  return 0;
}

static json_object *call_args(json_object *call) {
  json_object *fn = call ? G(call, "function") : 0;
  json_object *av = fn ? G(fn, "arguments") : 0;
  if(!av) return 0;
  if(json_object_get_type(av) == json_type_string) return json_tokener_parse(json_object_get_string(av));
  if(json_object_get_type(av) == json_type_object) return json_object_get(av);
  return 0;
}

typedef struct { char *path; int op; int locator; } FILE_ITEM;
typedef struct { char *text; char *tail; int locator; int failed; } ACTION_ITEM;

static void file_ledger_add(FILE_ITEM **v, size_t *n, size_t *cap, const char *path, int op, int locator) {
  size_t k = *n;
  for(size_t i = 0; i < *n; i++) {
    if(!strcmp((*v)[i].path, path)) { k = i; break; }
  }
  if(k == *n) {
    if(*n == *cap) { *cap = *cap ? *cap * 2 : 16; *v = xrealloc(*v, *cap * sizeof **v); }
    (*v)[*n].path = xstrdup(path);
    (*n)++;
  }
  FILE_ITEM it = { (*v)[k].path, op, locator };
  if(k + 1 < *n) memmove(&(*v)[k], &(*v)[k + 1], (*n - k - 1) * sizeof **v);
  (*v)[*n - 1] = it;
}

#define COMPACT_HEADER "[Earlier conversation compacted deterministically; this is not a new user request. " \
                       "Use recall with {\"query\":\"...\"} or {\"index\":N} to read original messages by #index.]\n"

typedef struct { size_t idx; char *role; char *text; } DLINE;

static int ledger_path_ok(const char *path) {
  return path && *path && !strchr(path, '\n') && !strchr(path, '\r');
}

/* Append dialogue excerpts from [from,to), newest-first selection but rendered
   chronologically. Only the newest lines that fit the remaining limit are kept. */
static void append_dialogue_lines(BUF *out, json_object *ms, size_t from, size_t to, size_t limit) {
  if(!out || !ms || limit < 24 || to <= from) return;
  DLINE *lines = 0; size_t n = 0, cap = 0, used = 0;
  for(size_t i = to; i > from; ) {
    i--;
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    const char *content = GS(m, "content");
    if(!role || !content || !*content) continue;
    if(strcmp(role, "user") && strcmp(role, "assistant")) continue;
    char *flat = flatten_clip(content, 300);
    size_t line_len = strlen(role) + strlen(flat) + 36;
    if(used + line_len > limit) { free(flat); continue; }
    if(n == cap) { cap = cap ? cap * 2 : 16; lines = xrealloc(lines, cap * sizeof *lines); }
    lines[n].idx = i;
    lines[n].role = xstrdup(role);
    lines[n].text = flat;
    n++;
    used += line_len;
  }
  for(size_t k = n; k > 0; k--) {
    DLINE *d = &lines[k - 1];
    bf(out, "#%zu %s: %s\n", d->idx, d->role, d->text);
    free(d->role);
    free(d->text);
  }
  free(lines);
}

typedef struct { char *path; int call_index; int result_index; int is_write; } TOUCH;
typedef struct { char *path; int count; int last_call; int result_index; const char *content; } RINFO;
typedef struct { char *path; char *content; int locator; int is_write; int reads; } WS;
typedef struct { WS *v; size_t n; } WS_LIST;
typedef struct { char *path; int order; } MUT;
typedef struct { char *path; int call_index; int result_index; int order; const char *content; } KR;

static void ws_list_free(WS_LIST *l) {
  if(!l) return;
  for(size_t i = 0; i < l->n; i++) { free(l->v[i].path); free(l->v[i].content); }
  free(l->v);
  l->v = 0;
  l->n = 0;
}

static void render_user_prompts(SB *s, json_object *ms, size_t len, size_t boundary) {
  int first_user = -1, last_user = -1;
  for(size_t i = 1; i < len; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    const char *role = m ? GS(m, "role") : 0;
    if(role && !strcmp(role, "user")) { if(first_user < 0) first_user = (int)i; last_user = (int)i; }
  }
  if(first_user > 0 && (size_t)first_user < boundary) {
    const char *c = GS(json_object_array_get_idx(ms, first_user), "content");
    char *clip = clip_head_tail(c ? c : "", MAX_PROMPT_CHARS);
    sb_printf(s, "First user request (#%d):\n%s\n", first_user, clip);
    free(clip);
  }
  if(last_user > 0 && (size_t)last_user < boundary && last_user != first_user) {
    const char *c = GS(json_object_array_get_idx(ms, last_user), "content");
    char *clip = clip_head_tail(c ? c : "", MAX_PROMPT_CHARS);
    sb_printf(s, "Latest user request (#%d):\n%s\n", last_user, clip);
    free(clip);
  }
}

static void render_ledgers(SB *s, json_object *ms, size_t boundary, RESULTS *rs) {
  FILE_ITEM *files = 0; size_t nfiles = 0, capfiles = 0;
  ACTION_ITEM *acts = 0; size_t nacts = 0, capacts = 0;
  for(size_t i = 1; i < boundary; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    if(!role || strcmp(role, "assistant")) continue;
    json_object *tc = G(m, "tool_calls");
    if(!tc || json_object_get_type(tc) != json_type_array) continue;
    for(size_t c = 0; c < json_object_array_length(tc); c++) {
      json_object *call = json_object_array_get_idx(tc, (int)c);
      json_object *fn = call ? G(call, "function") : 0;
      const char *name = fn ? GS(fn, "name") : 0;
      const char *id = call ? GS(call, "id") : 0;
      if(!name) continue;
      json_object *args = call_args(call);
      if(!strcmp(name, "read") || !strcmp(name, "write") || !strcmp(name, "edit")) {
        const char *path = args ? GS(args, "path") : 0;
        if(ledger_path_ok(path)) {
          int op = !strcmp(name, "read") ? 1 : 0;
          RESULT *r = result_find(rs, id);
          if(op == 0 && (!r || r->error)) { /* failed write/edit excluded */ }
          else {
            int loc = (op == 1 && r) ? r->index : (int)i;
            file_ledger_add(&files, &nfiles, &capfiles, path, op, loc);
          }
        }
      } else if(strcmp(name, "recall")) {
        if(nacts == capacts) { capacts = capacts ? capacts * 2 : 16; acts = xrealloc(acts, capacts * sizeof *acts); }
        RESULT *r = result_find(rs, id);
        BUF raw; bg(&raw);
        const char *cmd = args ? GS(args, "command") : 0;
        if(cmd) bs(&raw, cmd);
        else if(args) {
          const char *js = json_object_to_json_string_ext(args, JSON_C_TO_STRING_PLAIN);
          bs(&raw, js ? js : "{}");
        } else bs(&raw, "{}");
        char *flat = flatten_clip(raw.p ? raw.p : "", MAX_ACTION_CHARS);
        bfree(&raw);
        BUF line; bg(&line);
        bf(&line, "%s: %s", name, flat);
        free(flat);
        char *tail = 0;
        if(!strcmp(name, "bash") && r && r->content && !r->error)
          tail = output_tail_dup(r->content, MAX_ACTION_CHARS);
        acts[nacts].text = line.p ? line.p : xstrdup("");
        acts[nacts].tail = tail;
        acts[nacts].locator = r ? r->index : (int)i;
        acts[nacts].failed = r && r->error;
        nacts++;
      }
      if(args) json_object_put(args);
    }
  }
  if(nfiles) {
    sb_puts(s, "Files touched before the cut (newest first; read with recall {\"index\":N}):\n");
    size_t shown = 0;
    for(size_t k = nfiles; k > 0 && shown < MAX_LEDGER_LINES; k--) {
      FILE_ITEM *it = &files[k - 1];
      char *path = clip_head_tail(it->path, 200);
      sb_printf(s, "- %s %s (recall #%d)\n", it->op == 0 ? "wrote/edited" : "read", path, it->locator);
      free(path);
      shown++;
    }
    if(nfiles > shown) sb_printf(s, "+%zu older files: use recall\n", nfiles - shown);
  }
  if(nacts) {
    sb_puts(s, "Actions before the cut (newest first; recall {\"index\":N} for full output):\n");
    size_t shown = 0;
    for(size_t k = nacts; k > 0 && shown < MAX_ACTION_LINES; k--) {
      ACTION_ITEM *it = &acts[k - 1];
      sb_printf(s, "- %s%s (recall #%d)\n", it->text, it->failed ? " (failed)" : "", it->locator);
      if(it->tail) sb_printf(s, "  tail: %s\n", it->tail);
      shown++;
    }
    if(nacts > shown) sb_printf(s, "+%zu older calls: use recall\n", nacts - shown);
  }
  for(size_t i = 0; i < nfiles; i++) free(files[i].path);
  free(files);
  for(size_t i = 0; i < nacts; i++) { free(acts[i].text); free(acts[i].tail); }
  free(acts);
}

typedef struct { TOUCH *touches; size_t ntouches; RINFO *reads; size_t nreads; } WR_COLLECT;

static void wr_collect_free(WR_COLLECT *wr) {
  for(size_t i = 0; i < wr->ntouches; i++) free(wr->touches[i].path);
  free(wr->touches);
  for(size_t i = 0; i < wr->nreads; i++) free(wr->reads[i].path);
  free(wr->reads);
  memset(wr, 0, sizeof *wr);
}

static void collect_touches_reads(json_object *ms, size_t len, RESULTS *rs, WR_COLLECT *wr) {
  memset(wr, 0, sizeof *wr);
  TOUCH *touches = 0; size_t ntouches = 0, captouches = 0;
  RINFO *reads = 0; size_t nreads = 0, capreads = 0;
  for(size_t i = 1; i < len; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    if(!role || strcmp(role, "assistant")) continue;
    json_object *tc = G(m, "tool_calls");
    if(!tc || json_object_get_type(tc) != json_type_array) continue;
    for(size_t c = 0; c < json_object_array_length(tc); c++) {
      json_object *call = json_object_array_get_idx(tc, (int)c);
      json_object *fn = call ? G(call, "function") : 0;
      const char *name = fn ? GS(fn, "name") : 0;
      const char *id = call ? GS(call, "id") : 0;
      if(!name) continue;
      if(strcmp(name, "read") && strcmp(name, "write") && strcmp(name, "edit")) continue;
      json_object *args = call_args(call);
      const char *path = args ? GS(args, "path") : 0;
      RESULT *r = result_find(rs, id);
      if(ledger_path_ok(path)) {
        if(!strcmp(name, "write") || !strcmp(name, "edit")) {
          if(r && !r->error) {
            if(ntouches == captouches) { captouches = captouches ? captouches * 2 : 16; touches = xrealloc(touches, captouches * sizeof *touches); }
            touches[ntouches].path = xstrdup(path);
            touches[ntouches].call_index = (int)i;
            touches[ntouches].result_index = r->index;
            touches[ntouches].is_write = !strcmp(name, "write");
            ntouches++;
          }
        } else if(r && !r->error && r->content && *r->content && args &&
                  !G(args, "offset") && !G(args, "limit")) {
          size_t k = nreads;
          for(size_t j = 0; j < nreads; j++) if(!strcmp(reads[j].path, path)) { k = j; break; }
          if(k == nreads) {
            if(nreads == capreads) { capreads = capreads ? capreads * 2 : 16; reads = xrealloc(reads, capreads * sizeof *reads); }
            reads[nreads].path = xstrdup(path);
            reads[nreads].count = 0;
            nreads++;
          }
          reads[k].count++;
          reads[k].last_call = (int)i;
          reads[k].result_index = r->index;
          reads[k].content = r->content;
        }
      }
      if(args) json_object_put(args);
    }
  }
  wr->touches = touches;
  wr->ntouches = ntouches;
  wr->reads = reads;
  wr->nreads = nreads;
}

static void build_ws_entries(json_object *ms, size_t len, size_t boundary, WR_COLLECT *wr, WS_LIST *out) {
  int last_user = -1;
  for(size_t i = 1; i < len; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    const char *role = m ? GS(m, "role") : 0;
    if(role && !strcmp(role, "user")) last_user = (int)i;
  }
  size_t nws = 0, capws = 0;
  WS *ws = 0;
  /* latest successful touch per path */
  for(size_t t = 0; t < wr->ntouches; t++) {
    TOUCH *tc = &wr->touches[t];
    int later = 0;
    for(size_t u = t + 1; u < wr->ntouches; u++) {
      if(!strcmp(wr->touches[u].path, tc->path)) { later = 1; break; }
    }
    if(later) continue;
    if(tc->call_index < last_user) continue;
    int whole_in_tail = 0;
    for(size_t j = 0; j < wr->nreads; j++) {
      if(!strcmp(wr->reads[j].path, tc->path) && wr->reads[j].last_call > tc->call_index &&
         (size_t)wr->reads[j].result_index >= boundary) { whole_in_tail = 1; break; }
    }
    if(whole_in_tail) continue;
    size_t flen = 0; int e = 0;
    char *data = read_file_all(tc->path, &flen, &e);
    if(!data || !flen || flen > MAX_FILE_BYTES) { free(data); continue; }
    if(nws == capws) { capws = capws ? capws * 2 : 8; ws = xrealloc(ws, capws * sizeof *ws); }
    ws[nws].path = xstrdup(tc->path);
    ws[nws].content = data;
    ws[nws].locator = tc->result_index;
    ws[nws].is_write = tc->is_write;
    ws[nws].reads = 0;
    nws++;
  }
  /* read files: read whole more than once, last read before boundary, disk still equals recorded text */
  for(size_t j = 0; j < wr->nreads; j++) {
    RINFO *rd = &wr->reads[j];
    if(rd->count < 2) continue;
    if((size_t)rd->result_index >= boundary) continue;
    int already = 0;
    for(size_t k = 0; k < nws; k++) if(!strcmp(ws[k].path, rd->path)) { already = 1; break; }
    if(already) continue;
    size_t flen = 0; int e = 0;
    char *disk = read_file_all(rd->path, &flen, &e);
    if(!disk) continue;
    if(flen > MAX_FILE_BYTES || !rd->content || flen != strlen(rd->content) || memcmp(disk, rd->content, flen) != 0) {
      free(disk);
      continue;
    }
    if(nws == capws) { capws = capws ? capws * 2 : 8; ws = xrealloc(ws, capws * sizeof *ws); }
    ws[nws].path = xstrdup(rd->path);
    ws[nws].content = disk;
    ws[nws].locator = rd->result_index;
    ws[nws].is_write = 0;
    ws[nws].reads = rd->count;
    nws++;
  }
  /* sort read entries by reads desc, then locator desc (written entries stay first) */
  for(size_t a = 0; a < nws; a++) {
    for(size_t b = a + 1; b < nws; b++) {
      int a_w = ws[a].is_write, b_w = ws[b].is_write;
      int swap = 0;
      if(a_w && b_w) {
        if(ws[b].locator > ws[a].locator) swap = 1;
      } else if(!a_w && !b_w) {
        if(ws[b].reads > ws[a].reads || (ws[b].reads == ws[a].reads && ws[b].locator > ws[a].locator)) swap = 1;
      } else if(!a_w && b_w) swap = 1;
      if(swap) { WS tmp = ws[a]; ws[a] = ws[b]; ws[b] = tmp; }
    }
  }
  out->v = ws;
  out->n = nws;
}

static void print_working_set(SB *s, const WS_LIST *wsl) {
  if(!wsl->n) return;
  const WS *ws = wsl->v;
  int any = 0;
  for(size_t k = 0; k < wsl->n; k++) {
    BUF hdr; bg(&hdr);
    if(ws[k].is_write) bf(&hdr, "--- wrote/edited %s (as of #%d) ---\n", ws[k].path, ws[k].locator);
    else bf(&hdr, "--- read %s x%d (matches disk as of #%d) ---\n", ws[k].path, ws[k].reads, ws[k].locator);
    size_t need = hdr.n + strlen(ws[k].content) + 2;
    if(s->b.n + need <= s->budget) {
      if(!any) { sb_puts(s, "Working set (whole files; verify with read if changed):\n"); any = 1; }
      sb_add(s, hdr.p, hdr.n);
      sb_puts(s, ws[k].content);
      sb_puts(s, "\n");
    }
    bfree(&hdr);
  }
}

/* Working set: written/edited since the last user prompt, plus files read whole more than once. */
static void render_working_set(SB *s, json_object *ms, size_t len, size_t boundary, RESULTS *rs, WS_LIST *out) {
  WR_COLLECT wr;
  collect_touches_reads(ms, len, rs, &wr);
  build_ws_entries(ms, len, boundary, &wr, out);
  print_working_set(s, out);
  wr_collect_free(&wr);
}

/* Kept reads: newest whole successful reads from the prefix, not already in working set, not mutated by write/edit. */
static void render_kept_reads(SB *s, json_object *ms, size_t len, size_t boundary, RESULTS *rs, const WS_LIST *wsl) {
  KR *kr = 0; size_t nkr = 0, capkr = 0;
  MUT *mut = 0; size_t nmut = 0, capmut = 0;
  int order = 0;
  for(size_t i = 1; i < len; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    if(!role || strcmp(role, "assistant")) continue;
    json_object *tc = G(m, "tool_calls");
    if(!tc || json_object_get_type(tc) != json_type_array) continue;
    for(size_t c = 0; c < json_object_array_length(tc); c++) {
      json_object *call = json_object_array_get_idx(tc, (int)c);
      json_object *fn = call ? G(call, "function") : 0;
      const char *name = fn ? GS(fn, "name") : 0;
      const char *id = call ? GS(call, "id") : 0;
      if(!name) continue;
      order++;
      json_object *args = call_args(call);
      const char *path = args ? GS(args, "path") : 0;
      if(path && *path && (!strcmp(name, "write") || !strcmp(name, "edit"))) {
        if(nmut == capmut) { capmut = capmut ? capmut * 2 : 16; mut = xrealloc(mut, capmut * sizeof *mut); }
        mut[nmut].path = xstrdup(path);
        mut[nmut].order = order;
        nmut++;
      } else if(path && *path && !strcmp(name, "read") && args && !G(args, "offset") && !G(args, "limit")) {
        RESULT *r = result_find(rs, id);
        if(r && !r->error && r->content && *r->content && (size_t)r->index < boundary) {
          if(nkr == capkr) { capkr = capkr ? capkr * 2 : 8; kr = xrealloc(kr, capkr * sizeof *kr); }
          kr[nkr].path = xstrdup(path);
          kr[nkr].call_index = (int)i;
          kr[nkr].result_index = r->index;
          kr[nkr].order = order;
          kr[nkr].content = r->content;
          nkr++;
        }
      }
      if(args) json_object_put(args);
    }
  }
  int shown = 0;
  for(size_t k = nkr; k > 0 && shown < 4; k--) {
    KR *it = &kr[k - 1];
    int dup = 0;
    for(size_t j = 0; j < wsl->n; j++) if(!strcmp(wsl->v[j].path, it->path)) { dup = 1; break; }
    if(dup) continue;
    int dup_earlier = 0;
    for(size_t j = k; j < nkr; j++) if(!strcmp(kr[j].path, it->path)) { dup_earlier = 1; break; }
    if(dup_earlier) continue;
    int mutated = 0;
    for(size_t j = 0; j < nmut; j++) if(!strcmp(mut[j].path, it->path) && mut[j].order > it->order) { mutated = 1; break; }
    if(mutated) continue;
    size_t disk_len = 0; int disk_err = 0;
    char *disk = read_file_all(it->path, &disk_len, &disk_err);
    if(!disk || disk_len > MAX_FILE_BYTES || strlen(it->content) != disk_len ||
       memcmp(disk, it->content, disk_len) != 0) {
      free(disk);
      continue;
    }
    free(disk);
    BUF hdr; bg(&hdr);
    bf(&hdr, "Kept read (as recorded at #%d; no write or edit since):\nread %s:\n", it->result_index, it->path);
    size_t need = hdr.n + strlen(it->content) + 2;
    if(s->b.n + need > s->budget) { bfree(&hdr); continue; }
    sb_add(s, hdr.p, hdr.n);
    sb_puts(s, it->content);
    sb_puts(s, "\n");
    bfree(&hdr);
    shown++;
  }
  for(size_t i = 0; i < nkr; i++) free(kr[i].path);
  free(kr);
  for(size_t i = 0; i < nmut; i++) free(mut[i].path);
  free(mut);
}

/* Render the volatile summary sections (prompts, ledgers, working set, kept reads). */
static char *render_volatile_summary(json_object *ms, size_t len, size_t boundary, size_t budget) {
  SB s; bg(&s.b); s.budget = budget;
  RESULTS rs; results_build(&rs, ms, len);
  render_user_prompts(&s, ms, len, boundary);
  render_ledgers(&s, ms, boundary, &rs);
  WS_LIST wsl = { 0 };
  render_working_set(&s, ms, len, boundary, &rs, &wsl);
  render_kept_reads(&s, ms, len, boundary, &rs, &wsl);
  ws_list_free(&wsl);
  results_free(&rs);
  return s.b.p ? s.b.p : xstrdup("");
}

/* Build a summary in two parts: a cache-stable dialogue prefix (kept unchanged
   from the previous compaction while it fits) and freshly rebuilt volatile
   sections. */
static char *build_summary_parts(json_object *ms, size_t len, size_t boundary,
                                 const char *old_prefix, size_t old_fi, size_t char_budget,
                                 char **stable_out) {
  size_t stable_limit = (size_t)((double)char_budget * STABLE_CONSOLIDATE_AT);
  if(stable_limit > char_budget) stable_limit = char_budget;
  BUF stable; bg(&stable);
  if(old_prefix && *old_prefix && old_fi > 1 && old_fi <= boundary && strlen(old_prefix) <= stable_limit) {
    bs(&stable, old_prefix);
    if(stable.n < stable_limit)
      append_dialogue_lines(&stable, ms, old_fi, boundary, stable_limit - stable.n);
  } else {
    bs(&stable, COMPACT_HEADER);
    bs(&stable, "Dialogue excerpts:\n");
    if(stable.n < stable_limit)
      append_dialogue_lines(&stable, ms, 1, boundary, stable_limit - stable.n);
  }
  if(stable.n > char_budget) { stable.n = char_budget; if(stable.p) stable.p[stable.n] = 0; }
  size_t volatile_budget = char_budget > stable.n ? char_budget - stable.n : 0;
  char *volatile_part = volatile_budget > 0 ? render_volatile_summary(ms, len, boundary, volatile_budget) : 0;
  BUF out; bg(&out);
  if(stable.p) ba(&out, stable.p, stable.n);
  if(volatile_part) bs(&out, volatile_part);
  if(stable_out) *stable_out = stable.p ? xstrndup(stable.p, stable.n) : xstrdup("");
  free(volatile_part);
  bfree(&stable);
  return out.p ? out.p : xstrdup("");
}

/* ------------------------------------------------------------------------- */
/* Cut planning                                                              */

static int is_boundary_role(json_object *m) {
  const char *r = m ? GS(m, "role") : 0;
  return r && (!strcmp(r, "user") || !strcmp(r, "assistant"));
}

static size_t next_boundary(json_object *ms, size_t start, size_t len) {
  for(size_t i = start; i < len; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(is_boundary_role(m)) return i;
  }
  return len;
}

static size_t last_user_index(json_object *ms, size_t len) {
  size_t last = 0;
  for(size_t i = 1; i < len; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    const char *role = m ? GS(m, "role") : 0;
    if(role && !strcmp(role, "user")) last = i;
  }
  return last;
}

static size_t choose_boundary(json_object *ms, size_t len, size_t prev_fi, long room) {
  long max_tail = room / 2;
  if(max_tail > MAX_TAIL_TOKENS) max_tail = MAX_TAIL_TOKENS;
  if(max_tail < 0) max_tail = 0;
  size_t last_user = last_user_index(ms, len);
  if(last_user > 1 && last_user >= prev_fi && last_user < len) {
    long tail = estimate_msgs_range(ms, last_user, len);
    if(tail <= (long)((double)max_tail * OVERSIZED_TAIL_FACTOR) && tail <= room)
      return last_user;
  }
  size_t min_b = prev_fi > 1 ? prev_fi : 1;
  size_t boundary = len;
  long cost = 0;
  for(size_t i = len; i > min_b; ) {
    i--;
    json_object *m = json_object_array_get_idx(ms, (int)i);
    cost += msg_tokens(m);
    const char *role = m ? GS(m, "role") : 0;
    if(role && (!strcmp(role, "user") || !strcmp(role, "assistant")) && i > 1) {
      if(cost <= max_tail) boundary = i;
      else break;
    }
  }
  return boundary;
}

int tuck_compact(int force) {
  json_object *ms = SSN ? G(SSN, "messages") : 0;
  if(!ms || json_object_get_type(ms) != json_type_array) return 0;
  size_t len = json_object_array_length(ms);
  if(len < 3) return 0;
  int src = 0;
  long window = resolve_context_window(&src);
  long room = compute_room(window, CFG_RESERVE_TOKENS);
  long band = compute_band(room, CFG_CUT_AT);
  long before = estimate_current_request();
  if(!force && before <= band) return 0;

  size_t prev_fi = 1, old_fi = 0;
  const char *old_prefix = 0;
  json_object *oldco = valid_compaction();
  if(oldco) {
    int pf = GN(oldco, "first_kept_index", 1);
    if(pf > 1) { prev_fi = (size_t)pf; old_fi = (size_t)pf; }
    old_prefix = GS(oldco, "stable_prefix");
  }

  size_t boundary = choose_boundary(ms, len, prev_fi, room);
  /* boundary == len cuts every recent message. That is right for a huge tool
     block, but when the newest message is the user prompt itself, keep it:
     the model has to see what the user just asked, not a clipped excerpt. */
  size_t keep_user = 0;
  if(boundary >= len) {
    size_t last_user = last_user_index(ms, len);
    if(last_user > 1 && last_user == len - 1) {
      boundary = last_user;
      keep_user = last_user;
    }
  }
  if(boundary <= 1) return 0;

  long mandatory = 0;
  if(len) mandatory += msg_tokens(json_object_array_get_idx(ms, 0));
  mandatory += estimate_tools_tokens();
  long sum_cap = room / 4;
  if(sum_cap < 256) sum_cap = 256;
  if(sum_cap > 16000) sum_cap = 16000;

  char *summary = 0, *stable = 0;
  size_t chosen = boundary;
  long after = before;
  for(int attempt = 0; attempt < 16; attempt++) {
    long suffix = estimate_msgs_range(ms, chosen, len);
    long base = mandatory + suffix;
    long room_left = room > base ? room - base : 0;
    long before_left = before > base ? before - base - 1 : 0;
    long free_slack = room > base ? room - base : 0;
    long carry = free_slack / 4;
    if(!force && carry > before_left) carry = before_left;
    if(carry > sum_cap) carry = sum_cap;
    long allow = room_left;
    if(!force && before_left < allow) allow = before_left;
    if(allow < 0) allow = 0;
    if(carry > allow) carry = allow;
    if(carry < 0) carry = 0;
    size_t chars = (size_t)carry * 4;
    if(chars < 256) chars = 256;
    long max_chars = room_left * 4;
    if((long)chars > max_chars && max_chars > 0) chars = (size_t)max_chars;
    char *cand = build_summary_parts(ms, len, chosen, old_prefix, old_fi, chars, &stable);
    long cand_after = estimate_projection(cand, chosen);
    long target = base + carry;
    if(cand_after <= room && (force || (cand_after < before && cand_after <= target))) {
      summary = cand;
      after = cand_after;
      boundary = chosen;
      break;
    }
    free(cand);
    free(stable); stable = 0;
    if(keep_user && chosen >= keep_user) break; /* the prompt stays in the tail */
    size_t nb = next_boundary(ms, chosen + 1, len);
    if(nb <= chosen || chosen >= len) break;
    chosen = nb;
  }
  if(!summary) { free(stable); return 0; }

  json_object *co = json_object_new_object();
  A(co, "summary", S(summary));
  if(stable) A(co, "stable_prefix", S(stable));
  A(co, "first_kept_index", N((int)boundary));
  A(co, "tokens_before", N((int)(before > 2000000000L ? 2000000000L : before)));
  A(SSN, "compaction", co);
  free(summary);
  free(stable);
  session_tools_changed();
  session_save();
  eng_event_compacted(before, after, boundary);
  return 1;
}

int tuck_maybe_compact(void) {
  json_object *ms = SSN ? G(SSN, "messages") : 0;
  if(!ms || json_object_get_type(ms) != json_type_array) return 0;
  int src = 0;
  long window = resolve_context_window(&src);
  long room = compute_room(window, CFG_RESERVE_TOKENS);
  long band = compute_band(room, CFG_CUT_AT);
  long before = estimate_current_request();
  if(before <= band) return 0;
  return tuck_compact(0);
}

json_object *tuck_context_info(void) {
  int src = 0;
  long window = resolve_context_window(&src);
  long room = compute_room(window, CFG_RESERVE_TOKENS);
  long band = compute_band(room, CFG_CUT_AT);
  long est = estimate_current_request();
  const char *src_name = src == 1 ? "config/env" : src == 2 ? "api" : "default";
  json_object *o = json_object_new_object();
  A(o, "window", json_object_new_int64(window));
  A(o, "source", S(src_name));
  A(o, "reserve_tokens", json_object_new_int64(CFG_RESERVE_TOKENS));
  A(o, "cut_at", D(CFG_CUT_AT));
  A(o, "estimated", json_object_new_int64(est));
  A(o, "band", json_object_new_int64(band));
  A(o, "room", json_object_new_int64(room));
  json_object *co = valid_compaction();
  if(co) {
    json_object *c = json_object_new_object();
    A(c, "first_kept_index", N(GN(co, "first_kept_index", 0)));
    A(c, "tokens_before", N(GN(co, "tokens_before", 0)));
    A(o, "compaction", c);
  } else A(o, "compaction", json_object_new_null());
  return o;
}

/* ------------------------------------------------------------------------- */
/* Recall tool                                                               */

static void message_readable(BUF *b, json_object *m) {
  if(!m || json_object_get_type(m) != json_type_object) return;
  const char *content = GS(m, "content");
  if(content) bs(b, content);
  const char *role = GS(m, "role");
  if(role && !strcmp(role, "assistant")) {
    json_object *tc = G(m, "tool_calls");
    if(tc && json_object_get_type(tc) == json_type_array) {
      for(size_t i = 0; i < json_object_array_length(tc); i++) {
        json_object *call = json_object_array_get_idx(tc, (int)i);
        json_object *fn = call ? G(call, "function") : 0;
        const char *name = fn ? GS(fn, "name") : 0;
        if(name && !strcmp(name, "recall")) continue;
        json_object *av = fn ? G(fn, "arguments") : 0;
        const char *args = 0;
        if(av && json_object_get_type(av) == json_type_string) args = json_object_get_string(av);
        if(b->n) ba(b, "\n", 1);
        bf(b, "[tool_call %s] %s", name ? name : "?", args ? args : "{}");
      }
    }
  }
}

static int recall_err(TOOLRES *res, const char *msg) {
  res->text = xstrdup(msg);
  res->is_error = 1;
  return 0;
}

static int is_recall_result(json_object *ms, size_t len, json_object *m) {
  const char *role = m ? GS(m, "role") : 0;
  if(!role || strcmp(role, "tool")) return 0;
  const char *cid = GS(m, "tool_call_id");
  if(!cid) return 0;
  for(size_t j = 1; j < len; j++) {
    json_object *am = json_object_array_get_idx(ms, (int)j);
    if(!am || json_object_get_type(am) != json_type_object) continue;
    const char *ar = GS(am, "role");
    if(!ar || strcmp(ar, "assistant")) continue;
    json_object *tc = G(am, "tool_calls");
    if(!tc || json_object_get_type(tc) != json_type_array) continue;
    for(size_t c = 0; c < json_object_array_length(tc); c++) {
      json_object *call = json_object_array_get_idx(tc, (int)c);
      const char *id = call ? GS(call, "id") : 0;
      json_object *fn = call ? G(call, "function") : 0;
      const char *nm = fn ? GS(fn, "name") : 0;
      if(id && nm && !strcmp(id, cid) && !strcmp(nm, "recall")) return 1;
    }
  }
  return 0;
}

static int recall_read_index(json_object *ms, size_t len, long idx, long offset, long limit, TOOLRES *res) {
  if(idx < 1 || (size_t)idx >= len) {
    BUF b; bg(&b);
    bf(&b, "recall: index %ld is out of range (valid 1..%zu)", idx, len ? len - 1 : 0);
    res->text = b.p ? b.p : xstrdup("recall: index out of range");
    res->is_error = 1;
    return 0;
  }
  BUF txt; bg(&txt);
  message_readable(&txt, json_object_array_get_idx(ms, (int)idx));
  const char *role = GS(json_object_array_get_idx(ms, (int)idx), "role");
  size_t total = txt.n;
  if((size_t)offset > total) {
    BUF b; bg(&b);
    bf(&b, "#%ld %s: offset %ld is beyond end (%zu characters)", idx, role ? role : "?", offset, total);
    res->text = b.p ? b.p : xstrdup("");
    res->is_error = 1;
    bfree(&txt);
    return 0;
  }
  size_t take = (size_t)limit;
  if((size_t)offset + take > total) take = total - (size_t)offset;
  BUF out; bg(&out);
  bf(&out, "#%ld %s:\n", idx, role ? role : "?");
  ba(&out, txt.p ? txt.p + offset : "", take);
  if((size_t)offset + take < total)
    bf(&out, "\n[Showing chars %ld-%zu of %zu. Use offset=%zu to continue.]", offset, (size_t)offset + take, total, (size_t)offset + take);
  res->text = out.p ? out.p : xstrdup("");
  out.p = 0;
  res->is_error = 0;
  bfree(&out);
  bfree(&txt);
  return 0;
}

static int recall_search(json_object *ms, size_t len, const char *query, long limit, TOOLRES *res) {
  BUF out; bg(&out);
  int hits = 0;
  for(size_t i = 1; i < len && hits < MAX_RECALL_RESULTS; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    const char *role = m ? GS(m, "role") : 0;
    if(is_recall_result(ms, len, m)) continue;
    BUF txt; bg(&txt);
    message_readable(&txt, m);
    const char *tp = txt.p ? txt.p : "";
    char *pos = (query && *query) ? strcasestr(tp, query) : 0;
    if(pos) {
      size_t at = (size_t)(pos - tp);
      size_t start = at > 120 ? at - 120 : 0;
      size_t avail = txt.n - start;
      size_t take = avail > 600 ? 600 : avail;
      if(out.n && out.n + 8 < (size_t)limit) ba(&out, "\n---\n", 5);
      if(out.n < (size_t)limit) bf(&out, "#%zu %s:\n", i, role ? role : "?");
      if(out.n < (size_t)limit) {
        size_t left = (size_t)limit - out.n;
        if(take > left) take = left;
        ba(&out, tp + start, take);
      }
      hits++;
    }
    bfree(&txt);
    if(out.n >= (size_t)limit) break;
  }
  if(!hits) {
    bfree(&out);
    res->text = xstrdup("No matches found in history.");
    res->is_error = 0;
    return 0;
  }
  BUF final; bg(&final);
  bf(&final, "History matches for \"%s\" (%d shown; use {\"index\":N} to read a whole message):\n", query, hits);
  size_t room = (size_t)limit;
  if(final.n > room) { /* extremely long query; still return */ room = final.n + 1; }
  size_t take = out.n > room ? room : out.n;
  ba(&final, out.p ? out.p : "", take);
  res->text = final.p ? final.p : xstrdup("");
  final.p = 0;
  res->is_error = 0;
  bfree(&final);
  bfree(&out);
  return 0;
}

int tuck_recall_tool(json_object *args, TOOLRES *res) {
  json_object *ms = SSN ? G(SSN, "messages") : 0;
  if(!ms || json_object_get_type(ms) != json_type_array)
    return recall_err(res, "recall: no conversation history");
  size_t len = json_object_array_length(ms);
  const char *query = GS(args, "query");
  json_object *iv = G(args, "index");
  int has_index = is_json_number(iv);
  if(!query && !has_index)
    return recall_err(res, "recall: provide query or index");
  long limit = DEFAULT_RECALL_CHARS;
  if(G(args, "limit")) {
    if(!is_json_number(G(args, "limit")))
      return recall_err(res, "recall: limit must be a number");
    limit = GN(args, "limit", DEFAULT_RECALL_CHARS);
    if(limit < 1 || limit > MAX_RECALL_CHARS)
      return recall_err(res, "recall: limit must be between 1 and 16000 characters");
  }
  long offset = 0;
  if(G(args, "offset")) {
    if(!is_json_number(G(args, "offset")))
      return recall_err(res, "recall: offset must be a number");
    offset = GN(args, "offset", 0);
    if(offset < 0)
      return recall_err(res, "recall: offset must be a non-negative number");
  }
  if(has_index) return recall_read_index(ms, len, GN(args, "index", -1), offset, limit, res);
  if(!*query || strlen(query) > 256)
    return recall_err(res, "recall: query must be 1-256 characters");
  return recall_search(ms, len, query, limit, res);
}
