/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: the subagent tool. One subagent run is one forked engine
  process that attaches a pinned session (a new one, or an existing one by
  id), runs one full turn with its own system prompt, messages and compaction,
  streams display events back over a pipe, and returns its final reply plus
  the session id.

  A run is either blocking or a background job:

  - Blocking (default): the parent stays in the tool call and streams the
    child's events until the final reply. The child owns the inherited
    registries for the duration.
  - Background (`background: true`): the parent pre-creates the pinned session
    (so the session id is the job handle), forks, records a job marker, and
    returns at once. The child runs with its own session, writes its result to
    `<session>.result.json` atomically and exits; the parent's exit pipe closes
    on exit as the wake-up signal. `wait`, `list` and `cancel` operate on the
    job handle; waiting blocks with a deadline and never kills a job.

  Every child detaches the inherited MCP connections and starts private MCP
  servers, so concurrent children never share one JSON-RPC stream. Sessions
  with a live job marker cannot be resumed, keeping one writer per session
  file.
*/
#define _POSIX_C_SOURCE 200809L
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#define SA_WAIT_DEFAULT 60.0
#define SA_JOB_POLL_MS 100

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
/* Paths and job files                                                       */

static int sa_valid_job_id(const char *s) {
  if(!s || !*s || strlen(s) > 96) return 0;
  for(const char *p = s; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if(!(isalnum(c) || c == '-' || c == '_')) return 0;
  }
  return 1;
}

static char *sa_side_path(const char *sid, const char *suffix) {
  if(!SDIR || !*SDIR || !sa_valid_job_id(sid)) return 0;
  BUF b; bg(&b);
  bf(&b, "%s/%s.%s", SDIR, sid, suffix);
  return b.p;
}

static void sa_unlink_side(const char *sid) {
  char *p = sa_side_path(sid, "job.json");
  if(p) { unlink(p); free(p); }
  p = sa_side_path(sid, "result.json");
  if(p) { unlink(p); free(p); }
}

static json_object *sa_read_json_file(const char *path) {
  if(!path) return 0;
  size_t len = 0;
  char *b = slurp_file(path, &len);
  if(!b) return 0;
  json_object *o = json_tokener_parse(b);
  free(b);
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    return 0;
  }
  return o;
}

static int sa_pid_alive(pid_t pid) {
  if(pid <= 0) return 0;
  if(kill(pid, 0) == 0) return 1;
  return errno == EPERM;
}

/* A marker names the owning parent and (once spawned) the child. It is live
   while either process exists; once both are gone it is stale and swept so the
   session can be reused. */
static int sa_marker_live(const char *path, const char *sid) {
  json_object *o = sa_read_json_file(path);
  long long child = o ? jll(o, "pid") : 0;
  long long parent = o ? jll(o, "parent") : 0;
  if(o) json_object_put(o);
  if(child > 0 && sa_pid_alive((pid_t)child)) return 1;
  if(parent > 0 && sa_pid_alive((pid_t)parent)) return 1;
  sa_unlink_side(sid);
  return 0;
}

/* Atomically claims a session's job marker before a child is forked so two
   processes can never write one session file. Returns 0 with *busy set when
   another live job owns it, and -1 on a filesystem error. */
static int sa_claim_session(const char *sid, int *busy) {
  *busy = 0;
  char *mp = sa_side_path(sid, "job.json");
  if(!mp) return -1;
  if(SDIR && *SDIR) mkdir_p(SDIR);
  for(int attempt = 0; attempt < 3; attempt++) {
    int fd = open(mp, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if(fd >= 0) {
      char tmp[256];
      snprintf(tmp, sizeof tmp, "{\"id\":\"%s\",\"parent\":%d}", sid, (int)getpid());
      write_all(fd, tmp, strlen(tmp));
      close(fd);
      free(mp);
      return 0;
    }
    if(errno != EEXIST) { free(mp); return -1; }
    if(sa_marker_live(mp, sid)) { *busy = 1; free(mp); return 0; }
  }
  free(mp);
  return -1;
}

static void sa_unlink_marker(const char *sid) {
  char *p = sa_side_path(sid, "job.json");
  if(p) { unlink(p); free(p); }
}

static int sa_write_marker(const char *sid, pid_t child, const char *path) {
  json_object *m = json_object_new_object();
  A(m, "id", S(sid));
  A(m, "pid", N((int)child));
  A(m, "parent", N((int)getpid()));
  A(m, "started", json_object_new_int64((long long)time(0)));
  const char *j = json_object_to_json_string_ext(m, JSON_C_TO_STRING_PLAIN);
  int rc = (j && write_file_atomic(path, j, strlen(j), 1, 0600) == 0) ? 0 : -1;
  json_object_put(m);
  return rc;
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

/* SIGTERM asks a child to unwind: tool waits and provider streams check the
   cancel flag, so the child can stop its own MCP servers before exiting. */
static void sa_child_term(int s) {
  (void)s;
  if(SOLOUA_CUR) SOLOUA_CUR->in = 1;
}

static json_object *sa_done_json(int rc, const char *sid, const char *model,
                                 int requests, long long pt, long long ct,
                                 long long tt, const char *reply, const char *err) {
  json_object *done = json_object_new_object();
  A(done, "rc", N(rc));
  A(done, "session_id", S(sid ? sid : ""));
  A(done, "model", S(model ? model : ""));
  A(done, "requests", N(requests));
  A(done, "prompt_tokens", json_object_new_int64(pt));
  A(done, "completion_tokens", json_object_new_int64(ct));
  A(done, "total_tokens", json_object_new_int64(tt));
  A(done, "reply", S(reply ? reply : ""));
  if(err) A(done, "error", S(err));
  return done;
}

static void sa_child_emit_done(int fd, int background, const char *result_path,
                               json_object *done) {
  if(background) {
    const char *j = json_object_to_json_string_ext(done, JSON_C_TO_STRING_PLAIN);
    if(result_path && j)
      write_file_atomic(result_path, j, strlen(j), 1, 0600);
    return;
  }
  json_object *msg = json_object_new_object();
  A(msg, "done", json_object_get(done));
  ipc_send_json(fd, msg);
  json_object_put(msg);
}

static void sa_child_fail(int fd, int background, const char *result_path,
                          int rc, const char *err) {
  json_object *done = sa_done_json(rc, "", "", 0, 0, 0, 0, "", err ? err : "subagent failed");
  sa_child_emit_done(fd, background, result_path, done);
  json_object_put(done);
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
static void sa_child_run(int fd_out, int background, const char *result_path,
                         const char *prompt, const char *sid,
                         const char *model, json_object *tools) {
  soloua_ctx *ctx = SOLOUA_CUR;
  ctx->in = 0;
  ctx->tool_id = 0;
  ctx->subagent_depth++;
  /* A forked child inherits the parent's live MCP pipes; start private
     servers so concurrent children never share one JSON-RPC stream. */
  mcp_detach();
  mcp_init();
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
    mcp_shutdown();
    sa_child_fail(fd_out, background, result_path, 1,
                  rc == 1 ? "session not found" : "session cannot be loaded");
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
  ctx->on_event = background ? 0 : sa_child_event;

  long long pt0, ct0, tt0, pt1, ct1, tt1;
  int rq0 = 0, rq1 = 0;
  usage_totals(&pt0, &ct0, &tt0, &rq0);
  rc = ask(prompt, 0);
  usage_totals(&pt1, &ct1, &tt1, &rq1);

  const char *now = GS(SSN, "session_id");
  char *session_id = xstrdup(now ? now : "");
  char *model_id = xstrdup(MOD ? MOD : "");
  char *reply = sa_last_reply();
  /* Stop our private MCP servers before publishing the result: `done` then
     means the child is fully torn down (no orphaned servers, prompt reap). */
  mcp_shutdown();
  json_object *done = sa_done_json(rc, session_id, model_id, rq1 - rq0,
                                   pt1 - pt0, ct1 - ct0, tt1 - tt0,
                                   reply, 0);
  sa_child_emit_done(fd_out, background, result_path, done);
  json_object_put(done);
  free(session_id);
  free(model_id);
  free(reply);
}

/* ------------------------------------------------------------------------- */
/* Parent side: spawn, stream, wait, reap                                    */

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

/* Fork one subagent worker. Returns -1 on pipe failure, -2 on fork failure. */
static pid_t sa_spawn_child(const char *prompt, const char *sid, const char *model,
                            json_object *tools, int background,
                            const char *result_path, int *wake_fd_out) {
  int c2p[2];
  if(pipe(c2p) != 0) return -1;
  pid_t pid = fork();
  if(pid < 0) {
    close(c2p[0]);
    close(c2p[1]);
    return -2;
  }
  if(pid == 0) {
    close(c2p[0]);
    close_extra_fds(-1, c2p[1]);
    /* The child speaks through its IPC pipe; never hold or write the parent's
       stdin/stdout (a soloua-web worker protocol pipe, or the REPL tty). */
    int dn = open("/dev/null", O_RDWR);
    if(dn >= 0) {
      dup2(dn, 0);
      dup2(dn, 1);
      if(dn > 2) close(dn);
    }
    setpgid(0, 0);
    signal(SIGINT, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, sa_child_term);
    sa_child_run(c2p[1], background, result_path, prompt, sid, model, tools);
    close(c2p[1]);
    COV_DUMP();
    _exit(0);
  }
  close(c2p[1]);
  (void)setpgid(pid, pid);
  if(wake_fd_out) *wake_fd_out = c2p[0];
  else close(c2p[0]);
  return pid;
}

/* Ask a worker to unwind and stop its own MCP servers; SIGKILL is the
   backstop when it does not exit within the grace period. */
static void sa_kill_child(pid_t pid) {
  if(pid <= 0) return;
  kill(pid, SIGTERM);
  for(int i = 0; i < 100; i++) {
    int st = 0;
    if(waitpid_nointr(pid, &st, WNOHANG) == pid) return;
    struct timespec ts = { 0, 10000000 };
    nanosleep(&ts, 0);
  }
  kill(-pid, SIGKILL);
  kill(pid, SIGKILL);
  int st = 0;
  waitpid_nointr(pid, &st, 0);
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
  if(!r->done) sa_kill_child(pid);
  else {
    int ws = 0;
    waitpid_nointr(pid, &ws, 0);
  }
  close(fd);
  r->wall = now_mono() - started;
}

static void sa_format_result(BUF *text, const SA_RESULT *r) {
  if(r->session_id && *r->session_id) bf(text, "session: %s\n", r->session_id);
  if(r->outcome != SA_OK || !r->done) {
    bf(text, "\nsubagent failed: %s\n", r->error ? r->error : "unknown error");
    return;
  }
  const char *reply = r->reply ? r->reply : "";
  TRUNC tr;
  truncate_head(reply, strlen(reply), DEFAULT_MAX_LINES, DEFAULT_MAX_BYTES, &tr);
  bs(text, "\n");
  ba(text, tr.content, tr.len);
  if(tr.truncated) bs(text, "\n[reply truncated]");
  trunc_free(&tr);
  char wall[32];
  snprintf(wall, sizeof wall, "%.1fs", r->wall);
  bf(text, "\n\nsubagent: %s, %d request%s, tokens %lld (prompt %lld, completion %lld), %s wall\n",
     r->model && *r->model ? r->model : "model", r->requests, r->requests == 1 ? "" : "s",
     r->t_tok, r->p_tok, r->c_tok, wall);
}

static void sa_record_result_usage(const SA_RESULT *r) {
  if(r->done && (r->p_tok || r->c_tok || r->t_tok) && SOLOUA_CUR) {
    json_object *u = json_object_new_object();
    A(u, "prompt_tokens", json_object_new_int64(r->p_tok));
    A(u, "completion_tokens", json_object_new_int64(r->c_tok));
    A(u, "total_tokens", json_object_new_int64(r->t_tok));
    record_usage(u);
    json_object_put(u);
  }
}

static void sa_result_free(SA_RESULT *r) {
  free(r->error);
  free(r->session_id);
  free(r->model);
  free(r->reply);
}

/* Background job registry. Wake fds only signal child exit; results live in
   the session directory next to the session file. */

static int sa_job_find(const char *sid) {
  soloua_ctx *ctx = SOLOUA_CUR;
  if(!ctx || !sid) return -1;
  for(int i = 0; i < ctx->njobs; i++)
    if(ctx->jobs[i].sid && !strcmp(ctx->jobs[i].sid, sid)) return i;
  return -1;
}

static void sa_job_remove(int idx) {
  soloua_ctx *ctx = SOLOUA_CUR;
  SA_JOB *j = &ctx->jobs[idx];
  free(j->sid);
  if(j->wake_fd >= 0) close(j->wake_fd);
  ctx->jobs[idx] = ctx->jobs[ctx->njobs - 1];
  ctx->njobs--;
}

static void sa_job_add(const char *sid, pid_t pid, int wake_fd, double started) {
  soloua_ctx *ctx = SOLOUA_CUR;
  if(!ctx) return;
  if(ctx->njobs == ctx->cjobs) {
    ctx->cjobs = ctx->cjobs ? ctx->cjobs * 2 : 4;
    ctx->jobs = xrealloc(ctx->jobs, (size_t)ctx->cjobs * sizeof *ctx->jobs);
  }
  SA_JOB *j = &ctx->jobs[ctx->njobs++];
  memset(j, 0, sizeof *j);
  j->sid = xstrdup(sid);
  j->pid = pid;
  j->wake_fd = wake_fd;
  j->started = started;
}

static int sa_job_done(int idx) {
  soloua_ctx *ctx = SOLOUA_CUR;
  if(!ctx || idx < 0 || idx >= ctx->njobs) return 0;
  SA_JOB *j = &ctx->jobs[idx];
  if(j->exited) return 1;
  char *rp = sa_side_path(j->sid, "result.json");
  int have = rp && path_exists(rp);
  free(rp);
  if(have) return 1;
  if(j->pid > 0) {
    int st = 0;
    if(waitpid_nointr(j->pid, &st, WNOHANG) == j->pid) {
      j->exited = 1;
      return 1;
    }
  }
  return 0;
}

static void sa_collect_job(int idx, SA_RESULT *r) {
  memset(r, 0, sizeof *r);
  soloua_ctx *ctx = SOLOUA_CUR;
  SA_JOB *j = &ctx->jobs[idx];
  char *sid = xstrdup(j->sid);
  pid_t pid = j->pid;
  int exited = j->exited;
  double started = j->started;
  r->session_id = xstrdup(sid);
  char *rp = sa_side_path(sid, "result.json");
  json_object *done = rp ? sa_read_json_file(rp) : 0;
  if(done) {
    sa_read_done(r, done);
    json_object_put(done);
    r->outcome = r->rc == 0 ? SA_OK : SA_FAILED;
    if(!r->session_id || !*r->session_id) {
      free(r->session_id);
      r->session_id = xstrdup(sid);
    }
  } else {
    r->outcome = SA_FAILED;
    r->rc = 1;
    free(r->error);
    r->error = xstrdup("subagent exited before returning a result");
  }
  if(!exited && pid > 0) {
    int st = 0;
    waitpid_nointr(pid, &st, 0);
  }
  r->wall = now_mono() - started;
  sa_unlink_side(sid);
  free(rp);
  sa_job_remove(idx);
  free(sid);
}

static void sa_wait_timeout_text(TOOLRES *res, const char *target, double waited) {
  BUF b; bg(&b);
  bf(&b, "wait: timed out after %.1fs; still running: ", waited);
  if(target) bs(&b, target);
  else if(SOLOUA_CUR) {
    for(int i = 0; i < SOLOUA_CUR->njobs; i++) {
      if(i) bs(&b, ", ");
      bs(&b, SOLOUA_CUR->jobs[i].sid);
    }
  }
  bs(&b, "\nsubagent: background jobs keep running; wait again or list\n");
  free(res->text);
  res->text = b.p ? b.p : xstrdup("");
  res->is_error = 0;
}

static void sa_wait_job(TOOLRES *res, const char *target, double deadline) {
  soloua_ctx *ctx = SOLOUA_CUR;
  double started = now_mono();
  if(!ctx) { saerr(res, "subagent: no engine context"); return; }
  int any = !strcmp(target, "any");
  int idx = any ? -1 : sa_job_find(target);
  if(!any && idx < 0) {
    saerr(res, "subagent: unknown background job \"%s\"", target);
    return;
  }
  if(any && ctx->njobs == 0) {
    saerr(res, "subagent: no background jobs to wait for");
    return;
  }
  for(;;) {
    if(idx >= 0) {
      if(sa_job_done(idx)) break;
    } else {
      int hit = -1;
      for(int i = 0; i < ctx->njobs; i++)
        if(sa_job_done(i)) { hit = i; break; }
      if(hit >= 0) { idx = hit; break; }
    }
    if(ctx->in) {
      saerr(res, "subagent: wait interrupted; background jobs keep running");
      return;
    }
    if(deadline > 0) {
      double rem = deadline - now_mono();
      if(rem <= 0) {
        sa_wait_timeout_text(res, any ? 0 : target, now_mono() - started);
        return;
      }
    }
    int ms = SA_JOB_POLL_MS;
    if(deadline > 0) {
      double rem = deadline - now_mono();
      int rms = (int)(rem * 1000.0);
      if(rms < ms) ms = rms > 0 ? rms : 1;
    }
    if(idx >= 0) {
      int fd = ctx->jobs[idx].wake_fd;
      if(fd >= 0) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if(poll(&pfd, 1, ms) < 0 && errno != EINTR) {
          struct timespec ts = { 0, (long)ms * 1000000L };
          nanosleep(&ts, 0);
        }
      } else {
        struct timespec ts = { 0, (long)ms * 1000000L };
        nanosleep(&ts, 0);
      }
    } else {
      int n = ctx->njobs;
      struct pollfd *pfds = calloc((size_t)(n ? n : 1), sizeof *pfds);
      if(!pfds) {
        struct timespec ts = { 0, (long)ms * 1000000L };
        nanosleep(&ts, 0);
        continue;
      }
      for(int i = 0; i < n; i++) {
        pfds[i].fd = ctx->jobs[i].wake_fd;
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
      }
      if(poll(pfds, (nfds_t)n, ms) < 0 && errno != EINTR) {
        struct timespec ts = { 0, (long)ms * 1000000L };
        nanosleep(&ts, 0);
      }
      free(pfds);
    }
  }
  SA_RESULT r;
  sa_collect_job(idx, &r);
  BUF text; bg(&text);
  sa_format_result(&text, &r);
  sa_record_result_usage(&r);
  free(res->text);
  res->text = text.p ? text.p : xstrdup("");
  res->is_error = (r.outcome != SA_OK || !r.done) ? 1 : 0;
  sa_result_free(&r);
}

static void sa_list_jobs(TOOLRES *res) {
  soloua_ctx *ctx = SOLOUA_CUR;
  BUF b; bg(&b);
  int n = ctx ? ctx->njobs : 0;
  if(n == 0) bs(&b, "no background jobs\n");
  for(int i = 0; i < n; i++) {
    SA_JOB *j = &ctx->jobs[i];
    int done = sa_job_done(i);
    bf(&b, "%s: %s, started %.1fs ago\n", j->sid,
       done ? "done (not collected)" : "running", now_mono() - j->started);
  }
  free(res->text);
  res->text = b.p ? b.p : xstrdup("");
}

static void sa_cancel_job(TOOLRES *res, const char *sid) {
  soloua_ctx *ctx = SOLOUA_CUR;
  int idx = sa_job_find(sid);
  if(idx < 0) {
    saerr(res, "subagent: unknown background job \"%s\"", sid);
    return;
  }
  SA_JOB *j = &ctx->jobs[idx];
  pid_t pid = j->pid;
  int exited = j->exited;
  char *id = xstrdup(j->sid);
  if(!exited && pid > 0) sa_kill_child(pid);
  sa_unlink_side(id);
  sa_job_remove(idx);
  BUF b; bg(&b);
  bf(&b, "session: %s\ncanceled background job\n", id);
  free(res->text);
  res->text = b.p;
  free(id);
}

/* Kill and reap every job this process still owns and clear their job files
   so a later process never sees a stale busy session. */
void subagent_cleanup(void) {
  soloua_ctx *ctx = SOLOUA_CUR;
  if(!ctx) return;
  for(int i = 0; i < ctx->njobs; i++) {
    SA_JOB *j = &ctx->jobs[i];
    if(!j->exited && j->pid > 0) kill(j->pid, SIGTERM);
  }
  double deadline = now_mono() + 1.0;
  for(int i = 0; i < ctx->njobs; i++) {
    SA_JOB *j = &ctx->jobs[i];
    if(j->exited || j->pid <= 0) continue;
    for(;;) {
      int st = 0;
      if(waitpid_nointr(j->pid, &st, WNOHANG) == j->pid) { j->exited = 1; break; }
      if(now_mono() >= deadline) {
        kill(-j->pid, SIGKILL);
        kill(j->pid, SIGKILL);
        waitpid_nointr(j->pid, &st, 0);
        j->exited = 1;
        break;
      }
      struct timespec ts = { 0, 10000000 };
      nanosleep(&ts, 0);
    }
  }
  for(int i = 0; i < ctx->njobs; i++) {
    SA_JOB *j = &ctx->jobs[i];
    if(j->sid) sa_unlink_side(j->sid);
    free(j->sid);
    if(j->wake_fd >= 0) close(j->wake_fd);
  }
  free(ctx->jobs);
  ctx->jobs = 0;
  ctx->njobs = ctx->cjobs = 0;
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

static int sa_run_control(json_object *args, TOOLRES *res) {
  json_object *wv = G(args, "wait");
  json_object *lv = G(args, "list");
  json_object *cv = G(args, "cancel");
  int n = (wv ? 1 : 0) + (lv ? 1 : 0) + (cv ? 1 : 0);
  if(n > 1) {
    saerr(res, "subagent: specify only one of \"wait\", \"list\" or \"cancel\"");
    return 1;
  }
  if(G(args, "prompt") || G(args, "session") || G(args, "model") ||
     G(args, "tools") || G(args, "background")) {
    saerr(res, "subagent: \"wait\", \"list\" and \"cancel\" are control operations and cannot be combined with prompt, session, model, tools or background");
    return 1;
  }
  if(G(args, "timeout") && !wv) {
    saerr(res, "subagent: \"timeout\" only applies to \"wait\"");
    return 1;
  }
  if(wv) {
    if(json_object_get_type(wv) != json_type_string || !*json_object_get_string(wv)) {
      saerr(res, "subagent: \"wait\" must be a non-empty string (\"any\" or a job id)");
      return 1;
    }
    const char *target = json_object_get_string(wv);
    if(strcmp(target, "any") && !sa_valid_job_id(target)) {
      saerr(res, "subagent: invalid background job id \"%s\"", target);
      return 1;
    }
    double timeout = SA_WAIT_DEFAULT;
    json_object *tv = G(args, "timeout");
    if(tv) {
      if(!is_json_number(tv)) {
        saerr(res, "subagent: \"timeout\" must be a non-negative number");
        return 1;
      }
      timeout = json_object_get_type(tv) == json_type_int
                    ? (double)json_object_get_int64(tv)
                    : json_object_get_double(tv);
      if(!(timeout >= 0.0)) {
        saerr(res, "subagent: \"timeout\" must be a non-negative number");
        return 1;
      }
    }
    double deadline = timeout > 0 ? now_mono() + timeout : 0;
    sa_wait_job(res, target, deadline);
    return 1;
  }
  if(cv) {
    if(json_object_get_type(cv) != json_type_string || !*json_object_get_string(cv)) {
      saerr(res, "subagent: \"cancel\" must be a non-empty job id");
      return 1;
    }
    const char *id = json_object_get_string(cv);
    if(!sa_valid_job_id(id)) {
      saerr(res, "subagent: invalid background job id \"%s\"", id);
      return 1;
    }
    sa_cancel_job(res, id);
    return 1;
  }
  if(json_object_get_type(lv) != json_type_boolean || !json_object_get_boolean(lv)) {
    saerr(res, "subagent: \"list\" must be true");
    return 1;
  }
  sa_list_jobs(res);
  return 1;
}

int run_subagent_tool(json_object *args, TOOLRES *res, double deadline) {
  memset(res, 0, sizeof *res);
  res->dispatched = 1;
  if(G(args, "wait") || G(args, "list") || G(args, "cancel"))
    return sa_run_control(args, res);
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
  if(G(args, "background") && json_object_get_type(G(args, "background")) != json_type_boolean) {
    saerr(res, "subagent: \"background\" must be a boolean");
    return 1;
  }
  int background = GB(args, "background", 0);

  if(background) {
    char sidbuf[40] = "";
    int fresh = !(sid && *sid);
    if(!fresh) {
      snprintf(sidbuf, sizeof sidbuf, "%s", sid);
    } else if(session_create_child(SSN ? GS(SSN, "session_id") : 0, model, sidbuf, sizeof sidbuf) != 0) {
      saerr(res, "subagent: cannot create session file for the background job");
      return 1;
    }
    int busy = 0;
    if(sa_claim_session(sidbuf, &busy) != 0 || busy) {
      saerr(res, busy ? "subagent: session \"%s\" is busy with a subagent job; wait for it or cancel it first"
                      : "subagent: cannot create the background job file", sidbuf);
      if(fresh && SDIR) {
        char *sp = path_join(SDIR, sidbuf);
        if(sp) {
          size_t sl = strlen(sp);
          char *jp = malloc(sl + 6);
          if(jp) {
            sprintf(jp, "%s.json", sp);
            unlink(jp);
            free(jp);
          }
          free(sp);
        }
      }
      return 1;
    }
    char *result_path = sa_side_path(sidbuf, "result.json");
    char *marker_path = sa_side_path(sidbuf, "job.json");
    if(!result_path || !marker_path) {
      free(result_path);
      free(marker_path);
      sa_unlink_marker(sidbuf);
      saerr(res, "subagent: cannot resolve the background job file");
      return 1;
    }
    double started = now_mono();
    int fd = -1;
    pid_t pid = sa_spawn_child(prompt, sidbuf, model, tools, 1, result_path, &fd);
    if(pid < 0) {
      free(result_path);
      free(marker_path);
      sa_unlink_side(sidbuf);
      if(fresh && SDIR) {
        char *sp = path_join(SDIR, sidbuf);
        if(sp) {
          size_t sl = strlen(sp);
          char *jp = malloc(sl + 6);
          if(jp) {
            sprintf(jp, "%s.json", sp);
            unlink(jp);
            free(jp);
          }
          free(sp);
        }
      }
      saerr(res, pid == -1 ? "subagent: cannot create pipe"
                           : "subagent: cannot fork subagent worker");
      return 1;
    }
    int bad = sa_write_marker(sidbuf, pid, marker_path) != 0;
    free(result_path);
    free(marker_path);
    if(bad) {
      sa_kill_child(pid);
      close(fd);
      sa_unlink_side(sidbuf);
      saerr(res, "subagent: cannot write the background job file");
      return 1;
    }
    sa_job_add(sidbuf, pid, fd, started);
    BUF text; bg(&text);
    bf(&text, "session: %s\n", sidbuf);
    bf(&text, "background: started; wait with {\"wait\": \"%s\"} or {\"wait\": \"any\"} (no reply yet)\n",
       sidbuf);
    free(res->text);
    res->text = text.p ? text.p : xstrdup("");
    res->is_error = 0;
    return 1;
  }

  if(deadline > 0 && now_mono() >= deadline) {
    saerr(res, "subagent: deadline already expired");
    return 1;
  }
  /* A blocking run on an existing session also owns that session's marker so
     no concurrent process can start a job on it. */
  int have_sid = sid && *sid;
  char *marker_path = 0;
  if(have_sid) {
    int busy = 0;
    if(sa_claim_session(sid, &busy) != 0 || busy) {
      saerr(res, busy ? "subagent: session \"%s\" is busy with a subagent job; wait for it or cancel it first"
                      : "subagent: cannot create the session job file", sid);
      return 1;
    }
    marker_path = sa_side_path(sid, "job.json");
  }
  double started = now_mono();
  int fd = -1;
  pid_t pid = sa_spawn_child(prompt, sid, model, tools, 0, 0, &fd);
  if(pid < 0) {
    if(have_sid) sa_unlink_marker(sid);
    free(marker_path);
    saerr(res, pid == -1 ? "subagent: cannot create pipe"
                         : "subagent: cannot fork subagent worker");
    return 1;
  }
  if(have_sid && marker_path) {
    if(sa_write_marker(sid, pid, marker_path) != 0) {
      sa_kill_child(pid);
      close(fd);
      sa_unlink_marker(sid);
      free(marker_path);
      saerr(res, "subagent: cannot write the session job file");
      return 1;
    }
  }
  free(marker_path);
  SA_RESULT r;
  memset(&r, 0, sizeof r);
  sa_parent_loop(&r, pid, fd, deadline, started);
  if(have_sid) sa_unlink_marker(sid);
  sa_record_result_usage(&r);
  BUF text; bg(&text);
  sa_format_result(&text, &r);
  free(res->text);
  res->text = text.p ? text.p : xstrdup("");
  res->is_error = (r.outcome != SA_OK || !r.done) ? 1 : 0;
  sa_result_free(&r);
  return 1;
}
