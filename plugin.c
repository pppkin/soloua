/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua plugin hooks.

  Plugins are shared libraries exporting fixed hook symbols (see
  soloua_plugin.h). Each hook invocation runs in a fresh worker process
  (posix_spawn of the Soloua binary in --plugin-worker mode) so arbitrary
  plugin code cannot crash or hang the agent. The worker talks to the parent
  over a non-blocking socketpair: the plugin's call_tool() requests are
  forwarded to the parent, which executes tools without triggering hooks.
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "soloua.h"
#include "soloua_plugin.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <spawn.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <dirent.h>
#include <ctype.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

extern char **environ;

#define HOOK_USER_PROMPT 1u
#define HOOK_PRE_TOOL    2u
#define HOOK_POST_TOOL   4u
#define HOOK_TURN_END    8u

typedef struct {
  unsigned bit;
  const char *event;
  const char *symbol;
} HOOKINFO;

static const HOOKINFO HOOKS[] = {
  { HOOK_USER_PROMPT, "user_prompt", "soloua_hook_user_prompt" },
  { HOOK_PRE_TOOL,    "pre_tool",    "soloua_hook_pre_tool" },
  { HOOK_POST_TOOL,   "post_tool",   "soloua_hook_post_tool" },
  { HOOK_TURN_END,    "turn_end",    "soloua_hook_turn_end" },
};
#define NHOOKS ((int)(sizeof HOOKS / sizeof HOOKS[0]))

#define DEFAULT_HOOK_TIMEOUT_MS 10000u
#define PROBE_TIMEOUT_MS 5000u
#define MAX_LINE_BYTES (32u * 1024u * 1024u)
#define TURN_END_REPLY_MAX 4096u

typedef struct {
  char *name;      /* file stem, identity */
  char *path;      /* absolute shared library path */
  char *label;     /* optional descriptor display name */
  char *desc;      /* optional descriptor description */
  unsigned flags;
  unsigned timeout_ms;
  unsigned hooks;  /* bitmask */
  char *error;     /* probe/load error message when state is failed */
  int state;       /* PLUGIN_UNPROBED / PLUGIN_READY / PLUGIN_FAILED */
  int disabled;    /* runtime-disabled via /plugins disable */
} PLUGIN;

enum { PLUGIN_UNPROBED = 0, PLUGIN_READY, PLUGIN_FAILED };

static PLUGIN *PLUGINS = 0;
static int NPLUGIN = 0, CPLUGIN = 0;
static char **DISABLED = 0; /* disabled plugin names, kept across reloads */
static int NDISABLED = 0, CDISABLED = 0;
static int HOOK_BYPASS = 0;
static char *SELF_EXE = 0;
static int PLUGIN_INIT_DONE = 0;

/* ------------------------------------------------------------------------- */
/* Small line-oriented socket channel                                        */

typedef struct { int fd; char *buf; size_t n, c; } LINER;

static void liner_init(LINER *l, int fd) { l->fd = fd; l->buf = 0; l->n = l->c = 0; }
static void liner_free(LINER *l) { free(l->buf); l->buf = 0; l->n = l->c = 0; }

/* Line reader / writer outcomes (shared by probe and hook workers). */
typedef enum {
  LINER_OK = 0,
  LINER_EOF,
  LINER_TIMEOUT,
  LINER_INTERRUPTED,
  LINER_ERROR
} LINER_STATUS;

/* Returns 0 when a line was read; otherwise -1 with *status set. */
static int liner_read(LINER *l, BUF *out, double deadline, int check_in, int *status) {
  *status = LINER_OK;
  for(;;) {
    if(l->n) {
      char *nl = memchr(l->buf, '\n', l->n);
      if(nl) {
        size_t len = (size_t)(nl - l->buf);
        if(len && l->buf[len - 1] == '\r') len--;
        if(len) ba(out, l->buf, len);
        if(!out->p) bs(out, "");
        size_t rem = l->n - (size_t)((nl - l->buf) + 1);
        memmove(l->buf, nl + 1, rem);
        l->n = rem;
        return 0;
      }
    }
    if(l->n > MAX_LINE_BYTES) { *status = LINER_ERROR; return -1; }
    if(l->c - l->n < 4096) {
      size_t nc = l->c ? l->c * 2 : 8192;
      while(nc - l->n < 4096) nc *= 2;
      char *nb = realloc(l->buf, nc);
      if(!nb) { *status = LINER_ERROR; return -1; }
      l->buf = nb;
      l->c = nc;
    }
    int timeout_ms = -1;
    if(deadline > 0) {
      double rem = deadline - now_mono();
      if(rem <= 0) { *status = LINER_TIMEOUT; return -1; }
      long ms = (long)(rem * 1000.0);
      if(ms < 1) ms = 1;
      if(ms > 2147483000L) ms = 2147483000L;
      timeout_ms = (int)ms;
    }
    struct pollfd pf = { l->fd, POLLIN, 0 };
    int pr = poll(&pf, 1, timeout_ms);
    if(pr < 0) {
      if(errno == EINTR) {
        if(check_in && IN) { *status = LINER_INTERRUPTED; return -1; }
        continue;
      }
      *status = LINER_ERROR;
      return -1;
    }
    if(pr == 0) {
      if(check_in && IN) { *status = LINER_INTERRUPTED; return -1; }
      *status = LINER_TIMEOUT;
      return -1;
    }
    if(pf.revents & (POLLERR | POLLNVAL)) { *status = LINER_ERROR; return -1; }
    ssize_t r = read(l->fd, l->buf + l->n, l->c - l->n);
    if(r < 0) {
      if(errno == EINTR) continue;
      if(errno == EAGAIN || errno == EWOULDBLOCK) continue;
      *status = LINER_ERROR;
      return -1;
    }
    if(r == 0) { *status = LINER_EOF; return -1; }
    l->n += (size_t)r;
  }
}

typedef enum { IO_OK = 0, IO_INTERRUPTED, IO_TIMEOUT, IO_ERROR } IO_STATUS;

static int write_all_deadline(int fd, const char *buf, size_t len, double deadline, int check_in) {
  size_t off = 0;
  while(off < len) {
    if(check_in && IN) return IO_INTERRUPTED;
    int timeout_ms = -1;
    if(deadline > 0) {
      double rem = deadline - now_mono();
      if(rem <= 0) return IO_TIMEOUT;
      long ms = (long)(rem * 1000.0);
      if(ms < 1) ms = 1;
      if(ms > 2147483000L) ms = 2147483000L;
      timeout_ms = (int)ms;
    }
    struct pollfd pf = { fd, POLLOUT, 0 };
    int pr = poll(&pf, 1, timeout_ms);
    if(pr < 0) {
      if(errno == EINTR) {
        if(check_in && IN) return IO_INTERRUPTED;
        continue;
      }
      return IO_ERROR;
    }
    if(pr == 0) return IO_TIMEOUT;
    if(pf.revents & (POLLERR | POLLHUP | POLLNVAL)) return IO_ERROR;
    ssize_t w = write(fd, buf + off, len - off);
    if(w < 0) {
      if(errno == EINTR) continue;
      if(errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return IO_ERROR;
    }
    if(w == 0) return IO_ERROR;
    off += (size_t)w;
  }
  return IO_OK;
}

static int send_json_line(int fd, json_object *o, double deadline, int check_in) {
  const char *js = o ? json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN) : 0;
  if(!js) return IO_ERROR;
  BUF b; bg(&b);
  ba(&b, js, strlen(js));
  ba(&b, "\n", 1);
  int r = write_all_deadline(fd, b.p, b.n, deadline, check_in);
  bfree(&b);
  return r;
}

/* ------------------------------------------------------------------------- */
/* Worker side (--plugin-worker)                                             */

typedef struct {
  int fd;
  LINER *lin;
  BUF result;
  int has_result;
  BUF call_out;
  int fatal;
} WSTATE;

static void wstate_set_result(void *ctx, const char *json) {
  WSTATE *w = (WSTATE *)ctx;
  w->has_result = 0;
  w->result.n = 0;
  if(w->result.p) w->result.p[0] = 0;
  if(json) {
    bs(&w->result, json);
    w->has_result = 1;
  }
}

static const char *wstate_error(WSTATE *w, const char *msg) {
  json_object *o = json_object_new_object();
  A(o, "text", S(msg ? msg : "plugin error"));
  A(o, "is_error", B(1));
  const char *js = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  w->call_out.n = 0;
  if(w->call_out.p) w->call_out.p[0] = 0;
  bs(&w->call_out, js ? js : "{}");
  json_object_put(o);
  return w->call_out.p ? w->call_out.p : "{}";
}

static const char *wstate_call_tool(void *ctx, const char *name, const char *args_json) {
  WSTATE *w = (WSTATE *)ctx;
  if(w->fatal) return 0;
  if(!name) name = "";
  if(!args_json || !*args_json) args_json = "{}";
  json_object *args = json_tokener_parse(args_json);
  if(!args || json_object_get_type(args) != json_type_object) {
    if(args) json_object_put(args);
    return wstate_error(w, "plugin call_tool: args must be a JSON object");
  }
  json_object *req = json_object_new_object();
  A(req, "t", S("call"));
  A(req, "name", S(name));
  A(req, "args", args);
  int sr = send_json_line(w->fd, req, 0, 0);
  json_object_put(req);
  if(sr != 0) { w->fatal = 1; return 0; }
  BUF line; bg(&line);
  int st = 0;
  if(liner_read(w->lin, &line, 0, 0, &st) != 0) {
    bfree(&line);
    w->fatal = 1;
    return 0;
  }
  if(!line.n) {
    bfree(&line);
    return wstate_error(w, "plugin call_tool: empty host response");
  }
  w->call_out.n = 0;
  if(w->call_out.p) w->call_out.p[0] = 0;
  ba(&w->call_out, line.p, line.n);
  bfree(&line);
  return w->call_out.p;
}

static void worker_send_done(int fd, int ok, json_object *result, const char *error) {
  json_object *o = json_object_new_object();
  A(o, "t", S("done"));
  A(o, "ok", B(ok ? 1 : 0));
  if(result) A(o, "result", json_object_get(result));
  if(error) A(o, "error", S(error));
  send_json_line(fd, o, 0, 0);
  json_object_put(o);
}

static void worker_send_probe_error(int fd, const char *error) {
  json_object *o = json_object_new_object();
  A(o, "t", S("probe"));
  A(o, "ok", B(0));
  A(o, "error", S(error ? error : "probe failed"));
  send_json_line(fd, o, 0, 0);
  json_object_put(o);
}

static int worker_probe(int fd, const char *path) {
  dlerror();
  void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if(!h) {
    const char *e = dlerror();
    char msg[512];
    snprintf(msg, sizeof msg, "dlopen: %s", e ? e : "failed");
    worker_send_probe_error(fd, msg);
    return 1;
  }
  const soloua_plugin_desc *d = (const soloua_plugin_desc *)dlsym(h, "soloua_plugin");
  const char *name = 0, *desc = 0;
  unsigned flags = 0, timeout_ms = 0;
  if(d) {
    if(d->abi_version != SOLOUA_PLUGIN_ABI) {
      char msg[128];
      snprintf(msg, sizeof msg, "unsupported plugin ABI version %u (expected %u)",
               d->abi_version, SOLOUA_PLUGIN_ABI);
      worker_send_probe_error(fd, msg);
      return 1;
    }
    if(d->size < sizeof(soloua_plugin_desc)) {
      worker_send_probe_error(fd, "plugin descriptor is too small");
      return 1;
    }
    name = d->name;
    desc = d->description;
    flags = d->flags;
    timeout_ms = d->timeout_ms;
  }
  json_object *hooks = json_object_new_array();
  unsigned mask = 0;
  for(int i = 0; i < NHOOKS; i++) {
    dlerror();
    void *sym = dlsym(h, HOOKS[i].symbol);
    if(sym) {
      mask |= HOOKS[i].bit;
      json_object_array_add(hooks, S(HOOKS[i].event));
    }
  }
  if(!mask) {
    json_object_put(hooks);
    worker_send_probe_error(fd, "no soloua_hook_* symbols exported");
    return 1;
  }
  json_object *o = json_object_new_object();
  A(o, "t", S("probe"));
  A(o, "ok", B(1));
  if(name && *name) A(o, "name", S(name));
  if(desc && *desc) A(o, "description", S(desc));
  A(o, "flags", N((int)flags));
  A(o, "timeout_ms", N((int)timeout_ms));
  A(o, "hooks", hooks);
  send_json_line(fd, o, 0, 0);
  json_object_put(o);
  return 0;
}

static int worker_hook(int fd, const char *event, const char *path) {
  const HOOKINFO *hi = 0;
  for(int i = 0; i < NHOOKS; i++)
    if(!strcmp(HOOKS[i].event, event)) { hi = &HOOKS[i]; break; }
  if(!hi) {
    worker_send_done(fd, 0, 0, "unknown hook event");
    return 1;
  }
  dlerror();
  void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if(!h) {
    const char *e = dlerror();
    char msg[512];
    snprintf(msg, sizeof msg, "dlopen: %s", e ? e : "failed");
    worker_send_done(fd, 0, 0, msg);
    return 1;
  }
  dlerror();
  void *sym = dlsym(h, hi->symbol);
  if(!sym) {
    char msg[256];
    snprintf(msg, sizeof msg, "missing hook symbol %s", hi->symbol);
    worker_send_done(fd, 0, 0, msg);
    return 1;
  }
  LINER lin;
  liner_init(&lin, fd);
  BUF ctx; bg(&ctx);
  int st = 0;
  if(liner_read(&lin, &ctx, 0, 0, &st) != 0) {
    bfree(&ctx);
    liner_free(&lin);
    worker_send_done(fd, 0, 0, "failed to read hook context");
    return 1;
  }
  WSTATE ws;
  memset(&ws, 0, sizeof ws);
  ws.fd = fd;
  ws.lin = &lin;
  bg(&ws.result);
  bg(&ws.call_out);
  soloua_api api;
  memset(&api, 0, sizeof api);
  api.abi_version = SOLOUA_PLUGIN_ABI;
  api.size = (uint32_t)sizeof api;
  api.ctx = &ws;
  api.call_tool = wstate_call_tool;
  api.set_result = wstate_set_result;
  typedef int (*HOOKFN)(const soloua_api *, const char *);
  HOOKFN fn = (HOOKFN)sym;
  int rc = fn(&api, ctx.p ? ctx.p : "{}");
  int ret = 0;
  if(ws.fatal) {
    ret = 1;
  } else if(rc != 0) {
    char msg[96];
    snprintf(msg, sizeof msg, "hook returned %d", rc);
    worker_send_done(fd, 0, 0, msg);
    ret = 1;
  } else if(ws.has_result && ws.result.p && *ws.result.p) {
    json_object *dec = json_tokener_parse(ws.result.p);
    if(!dec) {
      worker_send_done(fd, 0, 0, "invalid decision JSON");
      ret = 1;
    } else {
      worker_send_done(fd, 1, dec, 0);
      json_object_put(dec);
    }
  } else {
    worker_send_done(fd, 1, 0, 0);
  }
  bfree(&ws.result);
  bfree(&ws.call_out);
  bfree(&ctx);
  liner_free(&lin);
  return ret;
}

int plugin_worker_main(int argc, char **argv) {
  if(argc < 5) return 2;
  int fd = atoi(argv[2]);
  if(fd < 0) return 2;
  close_extra_fds(fd, -1);
  const char *event = argv[3];
  const char *path = argv[4];
  signal(SIGPIPE, SIG_IGN);
  int fl = fcntl(fd, F_GETFL, 0);
  if(fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  int rc;
  if(!strcmp(event, "probe")) rc = worker_probe(fd, path);
  else rc = worker_hook(fd, event, path);
  /* Skip plugin destructors: a misbehaving plugin must not hang the worker. */
  close(fd);
  COV_DUMP();
  _exit(rc == 0 ? 0 : 1);
}

/* ------------------------------------------------------------------------- */
/* Parent side: worker process helpers                                       */

static char *self_exe(void) {
  if(SELF_EXE) return SELF_EXE;
#ifdef __APPLE__
  uint32_t sz = 0;
  _NSGetExecutablePath(0, &sz);
  char *tmp = malloc((size_t)sz + 1);
  if(!tmp) return 0;
  if(_NSGetExecutablePath(tmp, &sz) != 0) { free(tmp); return 0; }
  char resolved[PATH_MAX];
  if(realpath(tmp, resolved)) SELF_EXE = xstrdup(resolved);
  free(tmp);
#else
  size_t cap = 256;
  for(;;) {
    char *buf = malloc(cap);
    if(!buf) return 0;
    ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
    if(n < 0) { free(buf); return 0; }
    if((size_t)n < cap - 1) { buf[n] = 0; SELF_EXE = buf; break; }
    free(buf);
    cap *= 2;
    if(cap > 65536) return 0;
  }
#endif
  return SELF_EXE;
}

static int fd_above2(int fd, int *err) {
  if(fd > 2) return fd;
  int nfd = fcntl(fd, F_DUPFD, 3);
  if(nfd < 0) *err = errno;
  close(fd);
  return nfd;
}

static int spawn_worker(const char *event, const char *path, pid_t *pid_out, int *fd_out) {
  char *exe = self_exe();
  if(!exe) return ENOENT;
  int sv[2];
  if(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return errno ? errno : EIO;
  int ferr = 0;
  int pfd = fd_above2(sv[0], &ferr);
  int cfd = fd_above2(sv[1], &ferr);
  if(pfd < 0 || cfd < 0) {
    if(pfd >= 0) close(pfd);
    if(cfd >= 0) close(cfd);
    return ferr ? ferr : EMFILE;
  }
  int fl = fcntl(cfd, F_GETFD, 0);
  if(fl >= 0) fcntl(cfd, F_SETFD, fl & ~FD_CLOEXEC);
  char fdstr[32];
  snprintf(fdstr, sizeof fdstr, "%d", cfd);
  char *argv[] = { exe, "--plugin-worker", fdstr, (char *)event, (char *)path, 0 };
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addclose(&fa, pfd);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  /* A plugin (or a library it loads) must not corrupt the IPC channel or the
     front end's output by printing to stdout. */
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  pid_t pid = -1;
  int rc = posix_spawn(&pid, exe, &fa, 0, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(cfd);
  if(rc != 0) {
    close(pfd);
    return rc;
  }
  int pf = fcntl(pfd, F_GETFL, 0);
  if(pf >= 0) fcntl(pfd, F_SETFL, pf | O_NONBLOCK);
  *pid_out = pid;
  *fd_out = pfd;
  return 0;
}

static void wait_worker(pid_t pid, double deadline) {
  int st = 0;
  double min_until = now_mono() + 0.1;
  double until = deadline > 0 && deadline > min_until ? deadline : min_until;
  for(;;) {
    pid_t w = waitpid_nointr(pid, &st, WNOHANG);
    if(w == pid || w < 0) return;
    if(now_mono() >= until || IN) break;
    struct timespec ts = { 0, 1000000L };
    nanosleep(&ts, 0);
  }
  kill(pid, SIGKILL);
  waitpid_nointr(pid, &st, 0);
}

static void kill_worker(pid_t pid, int fd) {
  if(fd >= 0) close(fd);
  if(pid > 0) {
    kill(pid, SIGKILL);
    int st = 0;
    waitpid_nointr(pid, &st, 0);
  }
}

typedef struct {
  char *name;
  char *desc;
  unsigned flags;
  unsigned timeout_ms;
  unsigned hooks;
} PROBE;

static void probe_free(PROBE *p) {
  if(!p) return;
  free(p->name); free(p->desc);
  memset(p, 0, sizeof *p);
}

static int probe_collect(const char *path, double deadline, char **line_out, char **err_out) {
  pid_t pid = -1;
  int fd = -1;
  int rc = spawn_worker("probe", path, &pid, &fd);
  if(rc) {
    BUF b; bg(&b);
    bf(&b, "cannot start plugin worker: %s", strerror(rc));
    *err_out = b.p;
    return -1;
  }
  LINER lin;
  liner_init(&lin, fd);
  BUF line; bg(&line);
  int st = 0;
  int lr = liner_read(&lin, &line, deadline, 1, &st);
  close(fd);
  wait_worker(pid, deadline);
  liner_free(&lin);
  if(lr != 0) {
    BUF err; bg(&err);
    if(st == LINER_TIMEOUT) bf(&err, "plugin probe timed out");
    else if(st == LINER_INTERRUPTED) bf(&err, "plugin probe interrupted");
    else if(st == LINER_EOF) bf(&err, "plugin worker exited unexpectedly");
    else bf(&err, "plugin probe I/O error");
    *err_out = err.p;
    bfree(&line);
    return -1;
  }
  *line_out = line.p ? line.p : xstrdup("");
  return 0;
}

static int probe_parse(const char *line, PROBE *out, char **err_out) {
  json_object *o = json_tokener_parse(line ? line : "");
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    *err_out = xstrdup("invalid probe response from plugin worker");
    return -1;
  }
  const char *t = GS(o, "t");
  if(!t || strcmp(t, "probe")) {
    json_object_put(o);
    *err_out = xstrdup("invalid probe response from plugin worker");
    return -1;
  }
  if(!GB(o, "ok", 0)) {
    const char *e = GS(o, "error");
    *err_out = xstrdup(e && *e ? e : "plugin probe failed");
    json_object_put(o);
    return -1;
  }
  const char *name = GS(o, "name");
  const char *desc = GS(o, "description");
  if(name && *name) out->name = xstrdup(name);
  if(desc && *desc) out->desc = xstrdup(desc);
  out->flags = (unsigned)GN(o, "flags", 0);
  out->timeout_ms = (unsigned)GN(o, "timeout_ms", 0);
  json_object *ha = G(o, "hooks");
  if(ha && json_object_get_type(ha) == json_type_array) {
    for(size_t i = 0; i < json_object_array_length(ha); i++) {
      json_object *v = json_object_array_get_idx(ha, (int)i);
      if(!v || json_object_get_type(v) != json_type_string) continue;
      const char *ev = json_object_get_string(v);
      for(int k = 0; k < NHOOKS; k++)
        if(!strcmp(HOOKS[k].event, ev)) out->hooks |= HOOKS[k].bit;
    }
  }
  json_object_put(o);
  if(!out->hooks) {
    probe_free(out);
    *err_out = xstrdup("plugin exports no supported hooks");
    return -1;
  }
  return 0;
}

static int plugin_probe_path(const char *path, PROBE *out, char **err_out) {
  memset(out, 0, sizeof *out);
  *err_out = 0;
  double deadline = now_mono() + (double)PROBE_TIMEOUT_MS / 1000.0;
  char *line = 0;
  if(probe_collect(path, deadline, &line, err_out) != 0) return -1;
  int ok = probe_parse(line, out, err_out);
  free(line);
  return ok;
}

/* ------------------------------------------------------------------------- */
/* Parent side: running one hook                                             */

static int hook_answer_call(int fd, json_object *msg, double deadline, BUF *errmsg) {
  const char *cname = GS(msg, "name");
  if(!cname) cname = "";
  json_object *cargs = G(msg, "args");
  json_object *resp = json_object_new_object();
  if(!cargs || json_object_get_type(cargs) != json_type_object) {
    A(resp, "text", S("plugin call_tool: args must be a JSON object"));
    A(resp, "is_error", B(1));
  } else {
    TOOLRES res;
    memset(&res, 0, sizeof res);
    HOOK_BYPASS++;
    tool_execute(cname, cargs, &res, 1, deadline);
    HOOK_BYPASS--;
    A(resp, "text", S(res.text ? res.text : ""));
    A(resp, "is_error", B(res.is_error ? 1 : 0));
    if(res.structured) A(resp, "structured", json_object_get(res.structured));
    toolres_free(&res);
  }
  int sr = send_json_line(fd, resp, deadline, 1);
  json_object_put(resp);
  json_object_put(msg);
  if(sr != IO_OK) {
    if(sr == IO_INTERRUPTED) bs(errmsg, "hook interrupted");
    else if(sr == IO_TIMEOUT) bs(errmsg, "hook timed out");
    else bs(errmsg, "plugin worker disconnected");
    return -1;
  }
  return 0;
}

static int hook_handle_done(json_object *msg, json_object **decision_out, BUF *errmsg) {
  int ok = GB(msg, "ok", 0);
  int failed = 0;
  if(!ok) {
    const char *e = GS(msg, "error");
    bs(errmsg, e && *e ? e : "hook failed");
    failed = 1;
  } else {
    json_object *r = G(msg, "result");
    if(r && json_object_get_type(r) != json_type_null) {
      if(json_object_get_type(r) != json_type_object) {
        bs(errmsg, "hook decision must be a JSON object");
        failed = 1;
      } else {
        *decision_out = json_object_get(r);
      }
    }
  }
  json_object_put(msg);
  return failed ? -1 : 0;
}

static int hook_run_loop(LINER *lin, int fd, double deadline, json_object **decision_out, char **err_out) {
  *decision_out = 0;
  *err_out = 0;
  json_object *decision = 0;
  int failed = 0;
  BUF errmsg; bg(&errmsg);
  for(;;) {
    BUF line; bg(&line);
    int st = 0;
    int lr = liner_read(lin, &line, deadline, 1, &st);
    if(lr != 0) {
      if(st == LINER_TIMEOUT) bs(&errmsg, "hook timed out");
      else if(st == LINER_INTERRUPTED) bs(&errmsg, "hook interrupted");
      else if(st == LINER_EOF) bs(&errmsg, "plugin worker exited unexpectedly");
      else bs(&errmsg, "plugin worker I/O error");
      failed = 1;
      bfree(&line);
      break;
    }
    json_object *msg = json_tokener_parse(line.p ? line.p : "");
    bfree(&line);
    if(!msg || json_object_get_type(msg) != json_type_object) {
      if(msg) json_object_put(msg);
      bs(&errmsg, "invalid message from plugin worker");
      failed = 1;
      break;
    }
    const char *t = GS(msg, "t");
    if(t && !strcmp(t, "call")) {
      if(hook_answer_call(fd, msg, deadline, &errmsg) != 0) { failed = 1; break; }
      continue;
    }
    if(t && !strcmp(t, "done")) {
      if(hook_handle_done(msg, &decision, &errmsg) != 0) failed = 1;
      break;
    }
    json_object_put(msg);
    bs(&errmsg, "unexpected message from plugin worker");
    failed = 1;
    break;
  }
  if(failed) {
    if(decision) json_object_put(decision);
    *err_out = errmsg.p ? errmsg.p : xstrdup("hook failed");
    return -1;
  }
  bfree(&errmsg);
  *decision_out = decision;
  return 0;
}

static int run_plugin_hook(const PLUGIN *p, const char *event, const char *ctx_json,
                           double outer_deadline, json_object **decision_out, char **err_out) {
  *decision_out = 0;
  *err_out = 0;
  double now = now_mono();
  unsigned tmo = p->timeout_ms ? p->timeout_ms : DEFAULT_HOOK_TIMEOUT_MS;
  double deadline = now + (double)tmo / 1000.0;
  if(outer_deadline > 0 && outer_deadline < deadline) deadline = outer_deadline;
  if(now >= deadline) {
    *err_out = xstrdup("hook timed out");
    return -1;
  }
  pid_t pid = -1;
  int fd = -1;
  int rc = spawn_worker(event, p->path, &pid, &fd);
  if(rc) {
    BUF b; bg(&b);
    bf(&b, "cannot start plugin worker: %s", strerror(rc));
    *err_out = b.p;
    return -1;
  }
  LINER lin;
  liner_init(&lin, fd);
  BUF ctxline; bg(&ctxline);
  if(ctx_json) bs(&ctxline, ctx_json);
  ba(&ctxline, "\n", 1);
  int wst = write_all_deadline(fd, ctxline.p, ctxline.n, deadline, 1);
  bfree(&ctxline);
  if(wst == IO_INTERRUPTED || wst == IO_TIMEOUT) {
    char *msg = xstrdup(wst == IO_INTERRUPTED ? "hook interrupted" : "hook timed out");
    kill_worker(pid, fd);
    liner_free(&lin);
    *err_out = msg;
    return -1;
  }
  json_object *decision = 0;
  char *err = 0;
  int failed = hook_run_loop(&lin, fd, deadline, &decision, &err) != 0;
  close(fd);
  wait_worker(pid, deadline);
  liner_free(&lin);
  if(failed) {
    if(decision) json_object_put(decision);
    *err_out = err;
    return -1;
  }
  *decision_out = decision;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Discovery and startup                                                     */

static int plugin_cmp(const void *a, const void *b) {
  return strcmp(((const PLUGIN *)a)->name, ((const PLUGIN *)b)->name);
}

static int plugin_name_ok(const char *s) {
  if(!s || !*s) return 0;
  for(; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if(!(isalnum(c) || c == '_' || c == '-' || c == '.')) return 0;
  }
  return 1;
}

static void plugin_clear_fields(PLUGIN *p) {
  free(p->name); free(p->path); free(p->label); free(p->desc); free(p->error);
  memset(p, 0, sizeof *p);
}

static int find_plugin_index(const char *name) {
  for(int i = 0; i < NPLUGIN; i++)
    if(!strcmp(PLUGINS[i].name, name)) return i;
  return -1;
}

static void plugin_scan_dir(const char *dir) {
  if(!dir || !*dir) return;
  DIR *d = opendir(dir);
  if(!d) return;
  struct dirent *e;
  while((e = readdir(d))) {
    if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    const char *dot = strrchr(e->d_name, '.');
    if(!dot || dot == e->d_name) continue;
    const char *ext = dot + 1;
    int supported = !strcmp(ext, "so");
#ifdef __APPLE__
    if(!strcmp(ext, "dylib")) supported = 1;
#endif
    if(!supported) continue;
    size_t namelen = (size_t)(dot - e->d_name);
    char *name = xstrndup(e->d_name, namelen);
    if(!plugin_name_ok(name)) { free(name); continue; }
    char *full = path_join(dir, e->d_name);
    struct stat st;
    if(stat(full, &st) != 0 || !S_ISREG(st.st_mode)) { free(full); free(name); continue; }
    char rbuf[PATH_MAX];
    char *abs = realpath(full, rbuf);
    if(!abs) { free(full); free(name); continue; }
    int idx = find_plugin_index(name);
    if(idx >= 0) {
      free(PLUGINS[idx].path);
      PLUGINS[idx].path = xstrdup(abs);
      free(PLUGINS[idx].label);
      free(PLUGINS[idx].desc);
      free(PLUGINS[idx].error);
      PLUGINS[idx].label = 0;
      PLUGINS[idx].desc = 0;
      PLUGINS[idx].error = 0;
      PLUGINS[idx].flags = PLUGINS[idx].timeout_ms = PLUGINS[idx].hooks = 0;
      PLUGINS[idx].state = PLUGIN_UNPROBED;
    } else {
      if(NPLUGIN == CPLUGIN) {
        CPLUGIN = CPLUGIN ? CPLUGIN * 2 : 8;
        PLUGINS = xrealloc(PLUGINS, (size_t)CPLUGIN * sizeof *PLUGINS);
      }
      PLUGIN *p = &PLUGINS[NPLUGIN++];
      memset(p, 0, sizeof *p);
      p->name = xstrdup(name);
      p->path = xstrdup(abs);
    }
    free(full);
    free(name);
  }
  closedir(d);
}

static void plugin_free_all(void) {
  for(int i = 0; i < NPLUGIN; i++) plugin_clear_fields(&PLUGINS[i]);
  free(PLUGINS);
  PLUGINS = 0;
  NPLUGIN = CPLUGIN = 0;
}

static int disabled_find(const char *name) {
  for(int i = 0; i < NDISABLED; i++)
    if(!strcmp(DISABLED[i], name)) return 1;
  return 0;
}

static void disabled_set(const char *name, int on) {
  int idx = -1;
  for(int i = 0; i < NDISABLED; i++)
    if(!strcmp(DISABLED[i], name)) { idx = i; break; }
  if(on) {
    if(idx >= 0) return;
    if(NDISABLED == CDISABLED) {
      CDISABLED = CDISABLED ? CDISABLED * 2 : 4;
      DISABLED = xrealloc(DISABLED, (size_t)CDISABLED * sizeof *DISABLED);
    }
    DISABLED[NDISABLED++] = xstrdup(name);
  } else if(idx >= 0) {
    free(DISABLED[idx]);
    DISABLED[idx] = DISABLED[--NDISABLED];
  }
}

int plugin_reload(void) {
  plugin_free_all();
  char *cdir = config_dir();
  if(cdir) {
    char *d = path_join(cdir, "plugins");
    plugin_scan_dir(d);
    free(d);
    free(cdir);
  }
  char cwd[4096];
  if(getcwd(cwd, sizeof cwd)) {
    char *root = find_git_root(cwd);
    if(root && strcmp(root, cwd)) {
      char *d = path_join(root, ".soloua/plugins");
      plugin_scan_dir(d);
      free(d);
    }
    free(root);
    char *d = path_join(cwd, ".soloua/plugins");
    plugin_scan_dir(d);
    free(d);
  }
  if(NPLUGIN > 1) qsort(PLUGINS, (size_t)NPLUGIN, sizeof *PLUGINS, plugin_cmp);
  int loaded = 0;
  for(int i = 0; i < NPLUGIN; i++) {
    PLUGIN *p = &PLUGINS[i];
    p->disabled = disabled_find(p->name);
    PROBE pr;
    char *err = 0;
    if(plugin_probe_path(p->path, &pr, &err) == 0) {
      p->label = pr.name;
      p->desc = pr.desc;
      p->flags = pr.flags;
      p->timeout_ms = pr.timeout_ms;
      p->hooks = pr.hooks;
      p->state = PLUGIN_READY;
      loaded++;
      pr.name = 0;
      pr.desc = 0;
    } else {
      p->error = err ? err : xstrdup("plugin load failed");
      p->state = PLUGIN_FAILED;
      fprintf(stderr, "soloua: plugin \"%s\": %s\n", p->name, p->error);
    }
  }
  return loaded;
}

void plugin_init(void) {
  if(PLUGIN_INIT_DONE) return;
  PLUGIN_INIT_DONE = 1;
  plugin_reload();
}

void plugin_shutdown(void) {
  plugin_free_all();
  for(int i = 0; i < NDISABLED; i++) free(DISABLED[i]);
  free(DISABLED);
  DISABLED = 0;
  NDISABLED = CDISABLED = 0;
  free(SELF_EXE);
  SELF_EXE = 0;
  PLUGIN_INIT_DONE = 0;
}

static PLUGIN *plugin_lookup(const char *name) {
  int idx = find_plugin_index(name);
  if(idx >= 0) return &PLUGINS[idx];
  for(int i = 0; i < NPLUGIN; i++)
    if(PLUGINS[i].label && !strcmp(PLUGINS[i].label, name)) return &PLUGINS[i];
  return 0;
}

int plugin_set_enabled(const char *name, int enabled, char **err_out) {
  if(err_out) *err_out = 0;
  PLUGIN *p = plugin_lookup(name);
  if(!p) {
    if(err_out) {
      BUF b; bg(&b);
      bf(&b, "no plugin \"%s\"", name);
      *err_out = b.p;
    }
    return -1;
  }
  disabled_set(p->name, !enabled);
  p->disabled = !enabled;
  return 0;
}

static void hook_error_report(const PLUGIN *p, const char *event, unsigned bit,
                              char *err, char **deny_out) {
  const char *em = err && *err ? err : "hook failed";
  fprintf(stderr, "soloua: plugin \"%s\" (%s): %s\n", p->name, event, em);
  if(bit == HOOK_PRE_TOOL && (p->flags & SOLOUA_PLUGIN_FAIL_CLOSED)) {
    BUF b; bg(&b);
    bf(&b, "denied by plugin \"%s\": %s", p->name, em);
    if(deny_out) *deny_out = b.p;
    else bfree(&b);
  }
  free(err);
}

static int plugin_runs(const PLUGIN *p, unsigned bit) {
  return p->state == PLUGIN_READY && !p->disabled && (p->hooks & bit);
}

static int any_plugin_for(unsigned bit) {
  for(int i = 0; i < NPLUGIN; i++)
    if(plugin_runs(&PLUGINS[i], bit)) return 1;
  return 0;
}

static void ctx_common(json_object *o, const char *event) {
  A(o, "event", S(event));
  char cwd[4096];
  if(getcwd(cwd, sizeof cwd)) A(o, "cwd", S(cwd));
  if(SSN) {
    const char *sid = GS(SSN, "session_id");
    if(sid && *sid) A(o, "session_id", S(sid));
  }
}

static int decision_keys_ok(json_object *d, const char *a, const char *b, const char *c, char **err) {
  json_object_object_foreach(d, k, v) {
    (void)v;
    if((a && !strcmp(k, a)) || (b && !strcmp(k, b)) || (c && !strcmp(k, c))) continue;
    BUF e; bg(&e);
    bf(&e, "unknown decision field \"%s\"", k);
    if(err) *err = e.p;
    else bfree(&e);
    return 0;
  }
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Event chains                                                              */

char *plugin_user_prompt_hook(const char *prompt) {
  char *cur = xstrdup(prompt ? prompt : "");
  if(HOOK_BYPASS > 0 || !any_plugin_for(HOOK_USER_PROMPT)) return cur;
  for(int i = 0; i < NPLUGIN; i++) {
    PLUGIN *p = &PLUGINS[i];
    if(!plugin_runs(p, HOOK_USER_PROMPT)) continue;
    json_object *ctx = json_object_new_object();
    ctx_common(ctx, "user_prompt");
    A(ctx, "prompt", S(cur));
    const char *js = json_object_to_json_string_ext(ctx, JSON_C_TO_STRING_PLAIN);
    char *ctxs = xstrdup(js ? js : "{}");
    json_object_put(ctx);
    json_object *dec = 0;
    char *err = 0;
    int rc = run_plugin_hook(p, "user_prompt", ctxs, 0, &dec, &err);
    free(ctxs);
    if(rc != 0) {
      hook_error_report(p, "user_prompt", HOOK_USER_PROMPT, err, 0);
      if(dec) json_object_put(dec);
      continue;
    }
    char *verr = 0;
    if(dec && !decision_keys_ok(dec, "prompt", 0, 0, &verr)) {
      hook_error_report(p, "user_prompt", HOOK_USER_PROMPT, verr, 0);
      json_object_put(dec);
      continue;
    }
    json_object *pv = dec ? G(dec, "prompt") : 0;
    if(pv) {
      if(json_object_get_type(pv) != json_type_string) {
        hook_error_report(p, "user_prompt", HOOK_USER_PROMPT, xstrdup("decision field \"prompt\" must be a string"), 0);
      } else {
        char *nn = xstrndup(json_object_get_string(pv), (size_t)json_object_get_string_len(pv));
        free(cur);
        cur = nn;
      }
    }
    if(dec) json_object_put(dec);
  }
  return cur;
}

int plugin_pre_tool_hook(const char *tool, json_object *args, int nested,
                         double deadline, char **deny_out) {
  if(deny_out) *deny_out = 0;
  if(HOOK_BYPASS > 0 || !any_plugin_for(HOOK_PRE_TOOL)) return 0;
  json_object *ctx = json_object_new_object();
  ctx_common(ctx, "pre_tool");
  A(ctx, "tool", S(tool ? tool : ""));
  A(ctx, "args", args ? json_object_get(args) : json_object_new_object());
  A(ctx, "nested", B(nested ? 1 : 0));
  const char *js = json_object_to_json_string_ext(ctx, JSON_C_TO_STRING_PLAIN);
  char *ctxs = xstrdup(js ? js : "{}");
  json_object_put(ctx);
  int denied = 0;
  for(int i = 0; i < NPLUGIN; i++) {
    PLUGIN *p = &PLUGINS[i];
    if(!plugin_runs(p, HOOK_PRE_TOOL)) continue;
    json_object *dec = 0;
    char *err = 0;
    int rc = run_plugin_hook(p, "pre_tool", ctxs, deadline, &dec, &err);
    if(rc != 0) {
      hook_error_report(p, "pre_tool", HOOK_PRE_TOOL, err, deny_out);
      if(deny_out && *deny_out) { denied = 1; if(dec) json_object_put(dec); break; }
      if(dec) json_object_put(dec);
      continue;
    }
    char *verr = 0;
    if(dec && !decision_keys_ok(dec, "deny", 0, 0, &verr)) {
      hook_error_report(p, "pre_tool", HOOK_PRE_TOOL, verr, deny_out);
      if(deny_out && *deny_out) denied = 1;
      if(dec) json_object_put(dec);
      if(denied) break;
      continue;
    }
    json_object *dv = dec ? G(dec, "deny") : 0;
    if(dv) {
      if(json_object_get_type(dv) != json_type_string) {
        hook_error_report(p, "pre_tool", HOOK_PRE_TOOL, xstrdup("decision field \"deny\" must be a string"), deny_out);
        if(dec) json_object_put(dec);
        if(deny_out && *deny_out) { denied = 1; break; }
        continue;
      }
      const char *reason = json_object_get_string(dv);
      BUF b; bg(&b);
      if(reason && *reason) bf(&b, "denied by plugin \"%s\": %s", p->name, reason);
      else bf(&b, "denied by plugin \"%s\"", p->name);
      if(deny_out) *deny_out = b.p;
      else bfree(&b);
      denied = 1;
    }
    if(dec) json_object_put(dec);
    if(denied) break;
  }
  free(ctxs);
  return denied;
}

static int apply_post_decision(json_object *dec, TOOLRES *res, char **err) {
  if(!decision_keys_ok(dec, "result", 0, 0, err)) return 0;
  json_object *rv = 0;
  if(!json_object_object_get_ex(dec, "result", &rv) || !rv) return 1;
  if(json_object_get_type(rv) != json_type_object) {
    *err = xstrdup("decision field \"result\" must be an object");
    return 0;
  }
  json_object *tv = 0, *ev = 0, *sv = 0;
  int has_text = json_object_object_get_ex(rv, "text", &tv) ? 1 : 0;
  int has_err = json_object_object_get_ex(rv, "is_error", &ev) ? 1 : 0;
  int has_structured = json_object_object_get_ex(rv, "structured", &sv) ? 1 : 0;
  if(has_text && json_object_get_type(tv) != json_type_string) {
    *err = xstrdup("result.text must be a string");
    return 0;
  }
  if(has_err && json_object_get_type(ev) != json_type_boolean) {
    *err = xstrdup("result.is_error must be a boolean");
    return 0;
  }
  if(!decision_keys_ok(rv, "text", "is_error", "structured", err)) return 0;
  /* Validate complete before mutating. */
  char *new_text = 0;
  if(has_text)
    new_text = xstrndup(json_object_get_string(tv), (size_t)json_object_get_string_len(tv));
  else
    new_text = xstrdup(res->text ? res->text : "");
  int new_error = has_err ? (json_object_get_boolean(ev) ? 1 : 0) : res->is_error;
  json_object *new_structured = 0;
  if(has_structured && json_object_get_type(sv) != json_type_null)
    new_structured = json_object_get(sv);
  free(res->text);
  res->text = new_text;
  res->is_error = new_error;
  if(res->structured) json_object_put(res->structured);
  res->structured = new_structured;
  return 1;
}

void plugin_post_tool_hook(const char *tool, json_object *args, int nested,
                           TOOLRES *res, double deadline) {
  if(HOOK_BYPASS > 0 || !res || !any_plugin_for(HOOK_POST_TOOL)) return;
  for(int i = 0; i < NPLUGIN; i++) {
    PLUGIN *p = &PLUGINS[i];
    if(!plugin_runs(p, HOOK_POST_TOOL)) continue;
    json_object *ctx = json_object_new_object();
    ctx_common(ctx, "post_tool");
    A(ctx, "tool", S(tool ? tool : ""));
    A(ctx, "args", args ? json_object_get(args) : json_object_new_object());
    A(ctx, "nested", B(nested ? 1 : 0));
    json_object *ro = json_object_new_object();
    A(ro, "text", S(res->text ? res->text : ""));
    A(ro, "is_error", B(res->is_error ? 1 : 0));
    if(res->structured) A(ro, "structured", json_object_get(res->structured));
    A(ctx, "result", ro);
    const char *js = json_object_to_json_string_ext(ctx, JSON_C_TO_STRING_PLAIN);
    char *ctxs = xstrdup(js ? js : "{}");
    json_object_put(ctx);
    json_object *dec = 0;
    char *err = 0;
    int rc = run_plugin_hook(p, "post_tool", ctxs, deadline, &dec, &err);
    free(ctxs);
    if(rc != 0) {
      hook_error_report(p, "post_tool", HOOK_POST_TOOL, err, 0);
      if(dec) json_object_put(dec);
      continue;
    }
    if(dec) {
      char *verr = 0;
      if(!apply_post_decision(dec, res, &verr)) {
        hook_error_report(p, "post_tool", HOOK_POST_TOOL, verr, 0);
      }
      json_object_put(dec);
    }
  }
}

void plugin_turn_end_hook(const char *status, const char *reply, long long duration_ms) {
  if(HOOK_BYPASS > 0 || !any_plugin_for(HOOK_TURN_END)) return;
  char *r = 0;
  if(reply && *reply) {
    size_t n = strlen(reply);
    if(n > TURN_END_REPLY_MAX) {
      r = malloc(TURN_END_REPLY_MAX + 20);
      if(r) {
        memcpy(r, reply, TURN_END_REPLY_MAX);
        strcpy(r + TURN_END_REPLY_MAX, "...[truncated]");
      }
    } else r = xstrdup(reply);
  }
  if(!r) r = xstrdup("");
  json_object *ctx = json_object_new_object();
  ctx_common(ctx, "turn_end");
  A(ctx, "status", S(status ? status : "ok"));
  A(ctx, "duration_ms", json_object_new_int64(duration_ms > 0 ? duration_ms : 0));
  A(ctx, "subagent", B((SOLOUA_CUR && SOLOUA_CUR->subagent_depth > 0) ? 1 : 0));
  A(ctx, "reply", S(r));
  if(SSN) {
    const char *nm = GS(SSN, "name");
    if(nm && *nm) A(ctx, "session_name", S(nm));
  }
  const char *js = json_object_to_json_string_ext(ctx, JSON_C_TO_STRING_PLAIN);
  char *ctxs = xstrdup(js ? js : "{}");
  json_object_put(ctx);
  free(r);
  for(int i = 0; i < NPLUGIN; i++) {
    PLUGIN *p = &PLUGINS[i];
    if(!plugin_runs(p, HOOK_TURN_END)) continue;
    json_object *dec = 0;
    char *err = 0;
    int rc = run_plugin_hook(p, "turn_end", ctxs, 0, &dec, &err);
    if(rc != 0) hook_error_report(p, "turn_end", HOOK_TURN_END, err, 0);
    if(dec) json_object_put(dec);
  }
  free(ctxs);
}

json_object *plugin_list_info(void) {
  json_object *arr = json_object_new_array();
  for(int i = 0; i < NPLUGIN; i++) {
    PLUGIN *p = &PLUGINS[i];
    json_object *o = json_object_new_object();
    A(o, "name", S(p->name));
    A(o, "path", S(p->path ? p->path : ""));
    if(p->state == PLUGIN_FAILED) {
      A(o, "error", S(p->error ? p->error : "plugin load failed"));
      json_object_array_add(arr, o);
      continue;
    }
    BUF h; bg(&h);
    for(int k = 0; k < NHOOKS; k++) {
      if(!(p->hooks & HOOKS[k].bit)) continue;
      if(h.n) bs(&h, ",");
      bs(&h, HOOKS[k].event);
    }
    const char *label = p->label && *p->label ? p->label : p->name;
    A(o, "label", S(label));
    A(o, "hooks", S(h.p ? h.p : ""));
    A(o, "desc", S(p->desc ? p->desc : ""));
    A(o, "fail_closed", B((p->flags & SOLOUA_PLUGIN_FAIL_CLOSED) ? 1 : 0));
    A(o, "disabled", B(p->disabled ? 1 : 0));
    bfree(&h);
    json_object_array_add(arr, o);
  }
  json_object *out = json_object_new_object();
  A(out, "plugins", arr);
  return out;
}
