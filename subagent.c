/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: the subagent tool. One subagent run is one forked engine
  process that attaches a pinned session (a new one, or an existing one by
  id), runs one full turn with its own system prompt, messages and
  compaction, streams display events back over a pipe, and returns its final
  reply plus the session id. The parent stays blocked in the tool call, so
  the child owns the inherited registries (skills, MCP servers, plugins,
  custom tools) for the duration. Subagent sessions are ordinary pinned
  sessions in .soloua_sessions, so they can be resumed by the parent, by a
  web pane, or later by any front end.
*/
#define _POSIX_C_SOURCE 200809L
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

typedef enum {
  SA_OK = 0,     /* child ran a turn and returned a result */
  SA_FAILED,     /* validation, turn, or worker failure */
  SA_TIMED_OUT,  /* caller deadline expired */
  SA_INTERRUPTED /* Ctrl-C / soloua_cancel */
} SA_OUTCOME;

typedef struct {
  SA_OUTCOME outcome;
  int done;
  int rc;
  char *error;
  char *session_id;
  char *model;
  char *reply;
  int requests;
  long long p_tok, c_tok, t_tok;
  double wall;
} SA_RESULT;

static void saerr(TOOLRES *res, const char *fmt, ...) PRINTF_FMT(2, 3);
static void saerr(TOOLRES *res, const char *fmt, ...) {
  char tmp[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  free(res->text);
  res->text = xstrdup(tmp);
  res->is_error = 1;
}

/* ------------------------------------------------------------------------- */
/* Child side: one engine turn on a pinned session                           */

/* Only display events cross back to the parent. Lifecycle events (request,
   response_ready, turn_end) belong to the parent's own turn: forwarding the
   child's would corrupt pane and CLI turn state. */
static int sa_forwardable(const char *type) {
  static const char *const kinds[] = {
    "text", "text_delta", "text_end", "reasoning", "reasoning_end",
    "tool_start", "tool_end", "notice", "provider_error", "context_compacted", 0
  };
  for(int i = 0; kinds[i]; i++)
    if(!strcmp(type, kinds[i])) return 1;
  return 0;
}

static void sa_child_event(void *ud, const char *ev) {
  int fd = (int)(intptr_t)ud;
  if(!ev || !*ev) return;
  BUF line; bg(&line);
  bs(&line, "{\"ev\":");
  bs(&line, ev);
  bs(&line, "}\n");
  int bad = write_all(fd, line.p, line.n) != 0;
  bfree(&line);
  if(bad) _exit(0); /* parent is gone */
}

static void sa_child_send_done(int fd, json_object *done) {
  json_object *msg = json_object_new_object();
  A(msg, "done", json_object_get(done));
  ipc_send_json(fd, msg);
  json_object_put(msg);
}

static void sa_child_fail(int fd, int rc, const char *err) {
  json_object *done = json_object_new_object();
  A(done, "rc", N(rc));
  A(done, "session_id", S(""));
  A(done, "model", S(""));
  A(done, "error", S(err ? err : "subagent failed"));
  sa_child_send_done(fd, done);
  json_object_put(done);
}

static void sa_usage_totals(long long *pt, long long *ct, long long *tt, int *reqs) {
  json_object *us = SSN ? G(SSN, "usage") : 0;
  *pt = us ? jll(us, "prompt_tokens") : 0;
  *ct = us ? jll(us, "completion_tokens") : 0;
  *tt = us ? jll(us, "total_tokens") : 0;
  if(reqs) *reqs = us ? (int)jll(us, "requests") : 0;
}

static char *sa_last_reply(void) {
  json_object *ms = SSN ? G(SSN, "messages") : 0;
  if(!ms || json_object_get_type(ms) != json_type_array) return 0;
  for(size_t i = json_object_array_length(ms); i > 0; i--) {
    json_object *m = json_object_array_get_idx(ms, (int)(i - 1));
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    const char *co = GS(m, "content");
    if(role && !strcmp(role, "assistant") && co && *co) return xstrdup(co);
  }
  return 0;
}

/* Runs in the forked child; never returns to the parent's flow. */
static void sa_child_run(int fd_out, const char *prompt, const char *sid,
                         const char *model, json_object *tools) {
  soloua_ctx *ctx = SOLOUA_CUR;
  ctx->in = 0;
  ctx->tool_id = 0;
  ctx->subagent_depth++;
  if(tools && json_object_get_type(tools) == json_type_array) {
    size_t n = json_object_array_length(tools);
    ctx->tool_allow = calloc(n ? n : 1, sizeof *ctx->tool_allow);
    ctx->ntool_allow = 0;
    for(size_t i = 0; i < n; i++) {
      json_object *it = json_object_array_get_idx(tools, (int)i);
      const char *nm = it && json_object_get_type(it) == json_type_string
                           ? json_object_get_string(it) : 0;
      if(!nm || !*nm) continue;
      ctx->tool_allow[ctx->ntool_allow++] = xstrdup(nm);
    }
  }
  char *parent_sid = GS(SSN, "session_id") ? xstrdup(GS(SSN, "session_id")) : 0;
  int rc = session_attach(sid && *sid ? sid : "");
  if(rc != 0) {
    free(parent_sid);
    sa_child_fail(fd_out, 1, rc == 1 ? "session not found" : "session cannot be loaded");
    return;
  }
  if(sid && *sid) sync_globals_from_session();
  else if(parent_sid) A(SSN, "parent_session", S(parent_sid));
  free(parent_sid);
  if(model && *model) {
    setstr(&MOD, model);
    A(SSN, "model", S(MOD));
  }
  /* Rebuilds the tool schema and system prompt for this run's scope, resets
     the tuck cache, and saves the pinned session file. */
  sync_session_defaults();
  ctx->ud = (void *)(intptr_t)fd_out;
  ctx->on_event = sa_child_event;

  long long pt0, ct0, tt0, pt1, ct1, tt1;
  int rq0 = 0, rq1 = 0;
  sa_usage_totals(&pt0, &ct0, &tt0, &rq0);
  rc = ask(prompt, 0);
  sa_usage_totals(&pt1, &ct1, &tt1, &rq1);

  json_object *done = json_object_new_object();
  A(done, "rc", N(rc));
  const char *now = GS(SSN, "session_id");
  A(done, "session_id", S(now ? now : ""));
  A(done, "model", S(MOD ? MOD : ""));
  A(done, "requests", N(rq1 - rq0));
  A(done, "prompt_tokens", json_object_new_int64(pt1 - pt0));
  A(done, "completion_tokens", json_object_new_int64(ct1 - ct0));
  A(done, "total_tokens", json_object_new_int64(tt1 - tt0));
  char *reply = sa_last_reply();
  A(done, "reply", S(reply ? reply : ""));
  free(reply);
  sa_child_send_done(fd_out, done);
  json_object_put(done);
}

/* ------------------------------------------------------------------------- */
/* Parent side: stream child events, enforce deadline and cancel, reap       */

static void sa_read_done(SA_RESULT *r, json_object *d) {
  r->done = 1;
  r->rc = GN(d, "rc", 1);
  const char *s = GS(d, "session_id");
  if(s && *s) { free(r->session_id); r->session_id = xstrdup(s); }
  s = GS(d, "model");
  if(s && *s) { free(r->model); r->model = xstrdup(s); }
  s = GS(d, "reply");
  if(s) { free(r->reply); r->reply = xstrdup(s); }
  r->requests = GN(d, "requests", 0);
  r->p_tok = jll(d, "prompt_tokens");
  r->c_tok = jll(d, "completion_tokens");
  r->t_tok = jll(d, "total_tokens");
  s = GS(d, "error");
  if(r->rc != 0) {
    free(r->error);
    r->error = xstrdup(s && *s ? s : "subagent turn failed");
  }
}

static void sa_parent_loop(SA_RESULT *r, pid_t pid, int fd, double deadline, double started) {
  BUF inbuf; bg(&inbuf);
  volatile sig_atomic_t *cancel = SOLOUA_CUR ? &SOLOUA_CUR->in : 0;
  for(;;) {
    char *line = 0;
    int st = 0;
    if(ipc_read_line(fd, &inbuf, &line, deadline, cancel, &st) != 0) {
      if(st == IPC_TIMEOUT) {
        r->outcome = SA_TIMED_OUT;
        free(r->error); r->error = xstrdup("subagent timed out");
      } else if(st == IPC_INTERRUPTED) {
        r->outcome = SA_INTERRUPTED;
        free(r->error); r->error = xstrdup("subagent interrupted");
      } else {
        r->outcome = SA_FAILED;
        free(r->error);
        r->error = xstrdup(st == IPC_EOF ? "subagent exited before returning a result"
                                         : "subagent IPC error");
      }
      break;
    }
    json_object *msg = json_tokener_parse(line);
    free(line);
    if(!msg || json_object_get_type(msg) != json_type_object) {
      if(msg) json_object_put(msg);
      continue;
    }
    json_object *evj = G(msg, "ev");
    json_object *dn = G(msg, "done");
    if(evj && json_object_get_type(evj) == json_type_object) {
      const char *t = GS(evj, "type");
      if(t && sa_forwardable(t)) {
        json_object *ev = json_object_get(evj);
        const char *tid = SOLOUA_CUR ? SOLOUA_CUR->tool_id : 0;
        if(tid && *tid) A(ev, "sub", S(tid));
        eng_emit(ev);
      }
    } else if(dn && json_object_get_type(dn) == json_type_object) {
      sa_read_done(r, dn);
      r->outcome = r->rc == 0 ? SA_OK : SA_FAILED;
      json_object_put(msg);
      break;
    }
    json_object_put(msg);
  }
  bfree(&inbuf);
  if(!r->done) {
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
  }
  int ws = 0;
  waitpid_nointr(pid, &ws, 0);
  close(fd);
  r->wall = now_mono() - started;
}

/* ------------------------------------------------------------------------- */
/* Tool entry                                                                */

static int sa_parse_tools(TOOLRES *res, json_object *args, json_object **tools_out) {
  *tools_out = 0;
  json_object *tv = G(args, "tools");
  if(!tv) return 0;
  if(json_object_get_type(tv) != json_type_array) {
    saerr(res, "subagent: \"tools\" must be an array of tool names");
    return -1;
  }
  size_t n = json_object_array_length(tv);
  if(n == 0) {
    saerr(res, "subagent: \"tools\" must list at least one tool name");
    return -1;
  }
  for(size_t i = 0; i < n; i++) {
    json_object *it = json_object_array_get_idx(tv, (int)i);
    const char *nm = it && json_object_get_type(it) == json_type_string
                         ? json_object_get_string(it) : 0;
    if(!nm || !*nm) {
      saerr(res, "subagent: \"tools\" entries must be non-empty tool names");
      return -1;
    }
    if(!strcmp(nm, "subagent")) {
      saerr(res, "subagent: \"subagent\" cannot be granted to a subagent");
      return -1;
    }
    if(!tool_catalog_find(nm, 0)) {
      saerr(res, "subagent: unknown tool \"%s\" in \"tools\"", nm);
      return -1;
    }
  }
  *tools_out = tv;
  return 0;
}

int run_subagent_tool(json_object *args, TOOLRES *res, double deadline) {
  memset(res, 0, sizeof *res);
  res->dispatched = 1;
  const char *prompt = GS(args, "prompt");
  if(!prompt || !*prompt) {
    saerr(res, "subagent: \"prompt\" is required");
    return 1;
  }
  const char *sid = GS(args, "session");
  if(G(args, "session") && json_object_get_type(G(args, "session")) != json_type_string) {
    saerr(res, "subagent: \"session\" must be a session id string");
    return 1;
  }
  if(sid && *sid) {
    const char *mine = SSN ? GS(SSN, "session_id") : 0;
    if(mine && *mine && !strcmp(mine, sid)) {
      saerr(res, "subagent: \"session\" must not be this session's own id");
      return 1;
    }
    if(strchr(sid, '/') || strchr(sid, '\\') || strstr(sid, "..")) {
      saerr(res, "subagent: invalid session id \"%s\"", sid);
      return 1;
    }
    char *path = SDIR ? path_join(SDIR, sid) : 0;
    int have = path ? 0 : 1;
    if(path) {
      size_t pl = strlen(path);
      char *json_path = malloc(pl + 6);
      if(json_path) {
        sprintf(json_path, "%s.json", path);
        have = path_exists(json_path);
        free(json_path);
      }
      free(path);
    }
    if(!have) {
      saerr(res, "subagent: session \"%s\" not found", sid);
      return 1;
    }
  }
  const char *model = GS(args, "model");
  if(G(args, "model") && json_object_get_type(G(args, "model")) != json_type_string) {
    saerr(res, "subagent: \"model\" must be a model id string");
    return 1;
  }
  if(model && !*model) model = 0;
  json_object *tools = 0;
  if(sa_parse_tools(res, args, &tools) != 0) return 1;

  if(deadline > 0 && now_mono() >= deadline) {
    saerr(res, "subagent: deadline already expired");
    return 1;
  }
  double started = now_mono();
  int c2p[2];
  if(pipe(c2p) != 0) {
    saerr(res, "subagent: cannot create pipe");
    return 1;
  }
  pid_t pid = fork();
  if(pid < 0) {
    close(c2p[0]); close(c2p[1]);
    saerr(res, "subagent: cannot fork subagent worker");
    return 1;
  }
  if(pid == 0) {
    close(c2p[0]);
    close_extra_fds(-1, c2p[1]);
    setpgid(0, 0);
    signal(SIGINT, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    sa_child_run(c2p[1], prompt, sid, model, tools);
    close(c2p[1]);
    COV_DUMP();
    _exit(0);
  }
  close(c2p[1]);
  (void)setpgid(pid, pid);
  SA_RESULT r;
  memset(&r, 0, sizeof r);
  sa_parent_loop(&r, pid, c2p[0], deadline, started);

  if(r.done && (r.p_tok || r.c_tok || r.t_tok) && SOLOUA_CUR) {
    json_object *u = json_object_new_object();
    A(u, "prompt_tokens", json_object_new_int64(r.p_tok));
    A(u, "completion_tokens", json_object_new_int64(r.c_tok));
    A(u, "total_tokens", json_object_new_int64(r.t_tok));
    record_usage(u);
    json_object_put(u);
  }

  BUF text; bg(&text);
  if(r.session_id && *r.session_id) bf(&text, "session: %s\n", r.session_id);
  if(r.outcome != SA_OK || !r.done) {
    bf(&text, "\nsubagent failed: %s\n", r.error ? r.error : "unknown error");
    res->is_error = 1;
  } else {
    const char *reply = r.reply ? r.reply : "";
    TRUNC tr;
    truncate_head(reply, strlen(reply), DEFAULT_MAX_LINES, DEFAULT_MAX_BYTES, &tr);
    bs(&text, "\n");
    ba(&text, tr.content, tr.len);
    if(tr.truncated) bs(&text, "\n[reply truncated]");
    trunc_free(&tr);
    char wall[32];
    snprintf(wall, sizeof wall, "%.1fs", r.wall);
    bf(&text, "\n\nsubagent: %s, %d request%s, tokens %lld (prompt %lld, completion %lld), %s wall\n",
       r.model && *r.model ? r.model : "model", r.requests, r.requests == 1 ? "" : "s",
       r.t_tok, r.p_tok, r.c_tok, wall);
  }
  free(res->text);
  res->text = text.p ? text.p : xstrdup("");
  free(r.error);
  free(r.session_id);
  free(r.model);
  free(r.reply);
  return 1;
}
