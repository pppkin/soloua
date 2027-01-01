/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  soloua-web: minimal HTTP front end for libsoloua.

  One process serves a single-user localhost web UI. Every open pane is an
  engine worker process (worker.c) with its own workspace, working directory
  and pinned session, so panes run in parallel and never share engine state.
  The broker is one nonblocking poll() loop: HTTP connections, worker pipes
  and child reaping. Events from a worker stream to browsers over SSE, and
  commands queue per pane (one command in flight per worker).
*/
#define _POSIX_C_SOURCE 200809L

#include "libsoloua.h"
#include "util.h"
#include "web.h"
#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define MAX_HEADER (64 * 1024)
#define MAX_REQUEST (4 * 1024 * 1024)
#define MAX_OUTPUT (32 * 1024 * 1024)
#define MAX_CONNS 128
#define SSE_PING_SECONDS 2
#define MAX_PANES 32

typedef struct conn CONN;
typedef struct pane PANE;
typedef struct cmd CMD;

struct cmd {
  int id;
  CONN *waiter;
  char *line;
  CMD *next;
};

/* Pane lifecycle: STARTING -> READY -> DEAD, or STARTING -> FAILED. */
typedef enum {
  PANE_STARTING = 0, /* worker spawned, waiting for its ready line */
  PANE_READY,        /* worker reported ready and accepts commands */
  PANE_DEAD,         /* was ready, worker exited (kept in the pane list) */
  PANE_FAILED        /* never became ready (reaped, no ghost pane) */
} PANE_STATE;

struct pane {
  char id[8];
  char *workspace;
  pid_t pid;
  int to_child, from_child;
  PANE_STATE state;
  int busy;
  CMD *cur, *head, *tail;
  CONN *ready_waiter;
  BUF in;  /* partial line from the worker */
  BUF out; /* pending command bytes for the worker */
  PANE *next;
};

struct conn {
  int fd;
  BUF in;
  BUF out;
  int dispatched;
  int close_after;
  int sse;
  time_t pinged;
  int dead;
  PANE *pane;
  CONN *next;
};

static PANE *PANES;
static CONN *CONNS;
static int NEXT_CMD = 1;
static int NEXT_PANE = 1;
static volatile sig_atomic_t STOP;
static char *SELF_EXE;
static char *ROOT_DIR;
static char *WEB_ROOT;
static char *TOKEN;
static char *CONFIG_FILE;
static int PORT;

/* Turn-end push notifications go through the Raemote local webhook. */
static int NOTIFY = -1; /* -1: auto when Raemote webhook is configured */
static const char *NOTIFY_DEVICE = 0;
static const char *NOTIFY_APP = "soloua";
static double NOTIFY_MIN = 8.0;
static char *NOTIFY_URL, *NOTIFY_TOKEN;
static void notify_turn_end(PANE *p, json_object *ev);

/* Extra Host / Origin values accepted for a reverse proxy in front of us. */
#define MAX_PUBLIC 8
static const char *PUBLIC_HOST[MAX_PUBLIC];
static const char *PUBLIC_ORIGIN[MAX_PUBLIC];
static int N_PUBLIC;

/* ------------------------------------------------------------------------- */
/* Small local helpers (front ends only get inline helpers from util.h)      */

static void fd_write_all(int fd, const char *p, size_t n) {
  while(n) {
    ssize_t w = write(fd, p, n);
    if(w < 0) {
      if(errno == EINTR) continue;
      return;
    }
    p += w;
    n -= (size_t)w;
  }
}

static void set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if(fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static char *join_path(const char *a, const char *b) {
  BUF x; bg(&x);
  bs(&x, a);
  size_t n = strlen(a);
  if(n && a[n - 1] != '/') bs(&x, "/");
  bs(&x, b);
  return x.p;
}

static int is_dir(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static char *read_file(const char *path, size_t *len_out) {
  FILE *f = fopen(path, "rb");
  if(!f) return 0;
  BUF b; bg(&b);
  char buf[16384];
  size_t n;
  while((n = fread(buf, 1, sizeof buf, f)) > 0) ba(&b, buf, n);
  fclose(f);
  if(!b.p) bg(&b);
  if(len_out) *len_out = b.n;
  return b.p;
}

static char *resolve_self(const char *argv0) {
  char buf[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  if(n > 0) {
    buf[n] = 0;
    return xstrdup(buf);
  }
  if(argv0 && strchr(argv0, '/') && realpath(argv0, buf)) return xstrdup(buf);
  const char *path = getenv("PATH");
  if(argv0 && path) {
    const char *p = path;
    while(*p) {
      const char *e = strchr(p, ':');
      size_t n2 = e ? (size_t)(e - p) : strlen(p);
      BUF c; bg(&c);
      if(n2) {
        ba(&c, p, n2);
        bs(&c, "/");
      }
      bs(&c, argv0);
      int ok = access(c.p, X_OK) == 0;
      if(ok) return c.p;
      bfree(&c);
      p = e ? e + 1 : p + strlen(p);
    }
  }
  return xstrdup(argv0 ? argv0 : "soloua-web");
}

static void on_stop(int sig) {
  (void)sig;
  STOP = 1;
}

/* ------------------------------------------------------------------------- */
/* Connections                                                               */

static CONN *conn_find(int fd) {
  for(CONN *c = CONNS; c; c = c->next)
    if(c->fd == fd) return c;
  return 0;
}

static void conn_append(CONN *c, const char *s, size_t n) {
  if(!c || c->dead || !n) return;
  size_t extra = c->sse ? 20 : 0; /* chunk size line + CRLF */
  if(c->out.n + n + extra > MAX_OUTPUT) {
    c->dead = 1; /* slow or broken reader */
    return;
  }
  if(c->sse) {
    char sz[16];
    int sl = snprintf(sz, sizeof sz, "%zx\r\n", n);
    ba(&c->out, sz, (size_t)sl);
    ba(&c->out, s, n);
    ba(&c->out, "\r\n", 2);
    return;
  }
  ba(&c->out, s, n);
}

static void conn_forget(CONN *c) {
  for(PANE *p = PANES; p; p = p->next) {
    if(p->ready_waiter == c) p->ready_waiter = 0;
    if(p->cur && p->cur->waiter == c) p->cur->waiter = 0;
    for(CMD *k = p->head; k; k = k->next)
      if(k->waiter == c) k->waiter = 0;
  }
}

static void conn_close(CONN *c) {
  CONN **pp = &CONNS;
  while(*pp && *pp != c) pp = &(*pp)->next;
  if(*pp) *pp = c->next;
  conn_forget(c);
  if(c->fd >= 0) close(c->fd);
  bfree(&c->in);
  bfree(&c->out);
  free(c);
}

static CONN *conn_new(int fd) {
  CONN *c = calloc(1, sizeof *c);
  if(!c) return 0;
  c->fd = fd;
  bg(&c->in);
  bg(&c->out);
  c->next = CONNS;
  CONNS = c;
  return c;
}

static void conn_respond(CONN *c, int code, const char *ctype, const char *body, size_t len) {
  if(!c || c->close_after || c->dead) return;
  const char *reason = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 401 ? "Unauthorized"
                     : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed"
                     : code == 410 ? "Gone" : code == 413 ? "Payload Too Large" : code == 502 ? "Bad Gateway"
                     : "Internal Server Error";
  BUF h; bg(&h);
  bf(&h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
         "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
     code, reason, ctype, len);
  conn_append(c, h.p, h.n);
  bfree(&h);
  if(len) conn_append(c, body, len);
  c->close_after = 1;
}

static void conn_json(CONN *c, int code, const char *json) {
  if(!json) json = "{}";
  conn_respond(c, code, "application/json", json, strlen(json));
}

static void conn_error(CONN *c, int code, const char *msg) {
  if(!c) return;
  json_object *o = json_object_new_object();
  A(o, "error", S(msg ? msg : "error"));
  const char *j = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  conn_json(c, code, j);
  json_object_put(o);
}

/* ------------------------------------------------------------------------- */
/* Panes: one engine worker process each                                     */

static PANE *pane_find(const char *id) {
  for(PANE *p = PANES; p; p = p->next)
    if(!strcmp(p->id, id)) return p;
  return 0;
}

static int pane_alive(const PANE *p) {
  return p && (p->state == PANE_STARTING || p->state == PANE_READY);
}

static PANE *pane_by_fd(int fd, int write_end) {
  for(PANE *p = PANES; p; p = p->next) {
    if(!pane_alive(p)) continue;
    if(write_end ? p->to_child == fd : p->from_child == fd) return p;
  }
  return 0;
}

static void cmd_free(CMD *c) {
  if(!c) return;
  free(c->line);
  free(c);
}

static void pane_died(PANE *p, const char *why) {
  if(!pane_alive(p)) return;
  p->state = p->state == PANE_READY ? PANE_DEAD : PANE_FAILED;
  if(p->ready_waiter) {
    conn_error(p->ready_waiter, 502, why ? why : "engine exited");
    p->ready_waiter = 0;
  }
  if(p->cur) {
    if(p->cur->waiter) conn_error(p->cur->waiter, 502, why ? why : "engine exited");
    cmd_free(p->cur);
    p->cur = 0;
  }
  while(p->head) {
    CMD *c = p->head;
    p->head = c->next;
    if(c->waiter) conn_error(c->waiter, 502, why ? why : "engine exited");
    cmd_free(c);
  }
  p->tail = 0;
  p->busy = 0;
  if(p->to_child >= 0) close(p->to_child);
  if(p->from_child >= 0) close(p->from_child);
  p->to_child = p->from_child = -1;
  bfree(&p->out);
  json_object *ev = json_object_new_object();
  A(ev, "type", S("pane_exit"));
  A(ev, "reason", S(why ? why : ""));
  const char *line = json_object_to_json_string_ext(ev, JSON_C_TO_STRING_PLAIN);
  BUF b; bg(&b);
  bf(&b, "data: %s\n\n", line ? line : "{}");
  for(CONN *k = CONNS; k; k = k->next) {
    if(k->sse && k->pane == p) {
      conn_append(k, b.p, b.n);
      k->close_after = 1;
    }
  }
  bfree(&b);
  json_object_put(ev);
}

static void pane_pump(PANE *p) {
  while(p->state == PANE_READY && !p->busy && p->head) {
    CMD *c = p->head;
    p->head = c->next;
    if(!p->head) p->tail = 0;
    c->next = 0;
    p->cur = c;
    p->busy = 1;
    bs(&p->out, c->line);
    bs(&p->out, "\n");
  }
}

/* Serializes cmd into a queue entry; takes ownership of cmd. */
static void pane_enqueue(PANE *p, CONN *waiter, json_object *cmd) {
  if(!pane_alive(p)) {
    if(waiter) conn_error(waiter, 502, "engine exited");
    json_object_put(cmd);
    return;
  }
  CMD *c = calloc(1, sizeof *c);
  if(!c) {
    if(waiter) conn_error(waiter, 500, "out of memory");
    json_object_put(cmd);
    return;
  }
  int id = NEXT_CMD++;
  A(cmd, "id", json_object_new_int(id));
  const char *s = json_object_to_json_string_ext(cmd, JSON_C_TO_STRING_PLAIN);
  c->id = id;
  c->waiter = waiter;
  c->line = xstrdup(s ? s : "{}");
  if(p->tail) {
    p->tail->next = c;
    p->tail = c;
  } else p->head = p->tail = c;
  json_object_put(cmd);
  pane_pump(p);
}

static PANE *pane_spawn(CONN *waiter, const char *workspace, const char *sid) {
  int to_child[2], from_child[2];
  if(pipe(to_child) != 0) return 0;
  if(pipe(from_child) != 0) {
    close(to_child[0]);
    close(to_child[1]);
    return 0;
  }
  pid_t pid = fork();
  if(pid < 0) {
    close(to_child[0]);
    close(to_child[1]);
    close(from_child[0]);
    close(from_child[1]);
    return 0;
  }
  if(pid == 0) {
    setpgid(0, 0);
    dup2(to_child[0], 0);
    dup2(from_child[1], 1);
    long maxfd = sysconf(_SC_OPEN_MAX);
    if(maxfd < 0 || maxfd > 1024) maxfd = 1024;
    for(int fd = 3; fd < maxfd; fd++) close(fd);
    char *argv[] = { SELF_EXE, (char *)"--engine-worker", (char *)workspace,
                     (char *)(sid ? sid : ""), CONFIG_FILE ? CONFIG_FILE : (char *)"", 0 };
    execv(SELF_EXE, argv);
    _exit(127);
  }
  close(to_child[0]);
  close(from_child[1]);
  set_nonblock(to_child[1]);
  set_nonblock(from_child[0]);
  PANE *p = calloc(1, sizeof *p);
  if(!p) {
    close(to_child[1]);
    close(from_child[0]);
    return 0;
  }
  snprintf(p->id, sizeof p->id, "p%d", NEXT_PANE++);
  p->workspace = xstrdup(workspace);
  p->pid = pid;
  p->to_child = to_child[1];
  p->from_child = from_child[0];
  p->state = PANE_STARTING;
  bg(&p->in);
  bg(&p->out);
  p->ready_waiter = waiter;
  p->next = PANES;
  PANES = p;
  return p;
}

static void pane_line(PANE *p, const char *line) {
  json_object *o = json_tokener_parse(line);
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    return;
  }
  if(G(o, "ready")) {
    int ok = GB(o, "ready", 0);
    CONN *w = p->ready_waiter;
    if(p->state != PANE_STARTING) {
      json_object_put(o);
      return;
    }
    p->ready_waiter = 0;
    if(ok) {
      p->state = PANE_READY;
      if(w) {
        json_object *r = json_object_new_object();
        A(r, "id", S(p->id));
        A(r, "workspace", S(p->workspace));
        const char *j = json_object_to_json_string_ext(r, JSON_C_TO_STRING_PLAIN);
        conn_json(w, 200, j);
        json_object_put(r);
      }
      pane_pump(p);
    } else {
      const char *msg = GS(o, "error");
      if(w) conn_error(w, 500, msg ? msg : "engine failed to start");
      pane_died(p, msg ? msg : "engine failed to start");
    }
    json_object_put(o);
    return;
  }
  if(G(o, "res")) {
    int id = GN(o, "res", 0);
    CMD *c = p->cur;
    if(c && c->id == id) {
      p->cur = 0;
      p->busy = 0;
      json_object *result = G(o, "result");
      if(c->waiter) {
        if(GB(o, "ok", 0) && result) {
          const char *j = json_object_to_json_string_ext(result, JSON_C_TO_STRING_PLAIN);
          conn_json(c->waiter, 200, j ? j : "{}");
        } else {
          const char *msg = GS(o, "error");
          conn_error(c->waiter, 500, msg ? msg : "command failed");
        }
      }
      cmd_free(c);
      pane_pump(p);
    }
    json_object_put(o);
    return;
  }
  const char *evtype = GS(o, "type");
  if(evtype && !strcmp(evtype, "turn_end")) notify_turn_end(p, o);
  /* Anything else is an engine event: stream it to pane subscribers. */
  BUF b; bg(&b);
  bf(&b, "data: %s\n\n", line);
  for(CONN *k = CONNS; k; k = k->next)
    if(k->sse && k->pane == p) conn_append(k, b.p, b.n);
  bfree(&b);
  json_object_put(o);
}

static void pane_read(PANE *p) {
  char buf[16384];
  for(;;) {
    ssize_t n = read(p->from_child, buf, sizeof buf);
    if(n > 0) {
      ba(&p->in, buf, (size_t)n);
      if(p->in.n > MAX_OUTPUT) {
        pane_died(p, "engine output too large");
        return;
      }
      continue;
    }
    if(n == 0) {
      pane_died(p, "engine exited");
      return;
    }
    if(errno == EINTR) continue;
    if(errno == EAGAIN || errno == EWOULDBLOCK) break;
    pane_died(p, "engine read failed");
    return;
  }
  size_t start = 0;
  for(size_t i = 0; i < p->in.n; i++) {
    if(p->in.p[i] != '\n') continue;
    p->in.p[i] = 0;
    size_t len = i - start;
    if(len && p->in.p[start + len - 1] == '\r') p->in.p[start + len - 1] = 0;
    if(len) pane_line(p, p->in.p + start);
    if(!pane_alive(p)) return;
    start = i + 1;
  }
  if(start) {
    memmove(p->in.p, p->in.p + start, p->in.n - start);
    p->in.n -= start;
    p->in.p[p->in.n] = 0;
  }
}

static void pane_flush(PANE *p) {
  while(p->out.n > 0) {
    ssize_t w = write(p->to_child, p->out.p, p->out.n);
    if(w > 0) {
      memmove(p->out.p, p->out.p + w, p->out.n - (size_t)w);
      p->out.n -= (size_t)w;
      p->out.p[p->out.n] = 0;
      continue;
    }
    if(w < 0 && errno == EINTR) continue;
    if(w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    pane_died(p, "engine write failed");
    return;
  }
}

static void pane_free(PANE *p) {
  if(p->to_child >= 0) close(p->to_child);
  if(p->from_child >= 0) close(p->from_child);
  if(pane_alive(p)) kill(-p->pid, SIGTERM);
  for(CONN *k = CONNS; k; k = k->next)
    if(k->sse && k->pane == p) {
      k->pane = 0;
      k->close_after = 1;
    }
  if(p->cur) cmd_free(p->cur);
  while(p->head) {
    CMD *c = p->head;
    p->head = c->next;
    cmd_free(c);
  }
  bfree(&p->in);
  bfree(&p->out);
  free(p->workspace);
  free(p);
}

/* Removes and frees a pane: fails waiters, notifies subscribers. */
static void pane_kill(PANE *p, const char *why) {
  PANE **pp = &PANES;
  while(*pp && *pp != p) pp = &(*pp)->next;
  if(*pp) *pp = p->next;
  pane_died(p, why);
  pane_free(p);
}


/* ------------------------------------------------------------------------- */
/* Raemote turn-end notifications                                            */

static char *trim_ws(char *s) {
  while(*s == ' ' || *s == '\t') s++;
  char *e = s + strlen(s);
  while(e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
  return s;
}

static void strip_toml_value(char *v) {
  if(*v == '"' || *v == '\'') {
    char q = *v;
    char *end = strchr(v + 1, q);
    if(end) *end = 0;
    memmove(v, v + 1, strlen(v + 1) + 1);
    return;
  }
  char *hash = strchr(v, '#');
  if(hash) *hash = 0;
  char *e = v + strlen(v);
  while(e > v && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
}

static char *read_text_file(const char *path) {
  FILE *f = path && *path ? fopen(path, "rb") : 0;
  if(!f) return 0;
  BUF b; bg(&b);
  char tmp[4096];
  for(;;) {
    size_t n = fread(tmp, 1, sizeof tmp, f);
    if(!n) break;
    ba(&b, tmp, n);
  }
  fclose(f);
  if(!b.p) b.p = xstrdup("");
  return b.p;
}

/* Reads [webhook] token/bind (and enabled) from the Raemote config. */
static void load_raemote_notify(void) {
  if(NOTIFY == 0) return;
  char *pathbuf = 0;
  const char *path = getenv("SOLOUA_RAEMOTE_CONFIG");
  if(!path || !*path) {
    const char *home = getenv("HOME");
    if(home && *home) {
      BUF b; bg(&b);
      bf(&b, "%s/.raemote/config.toml", home);
      pathbuf = b.p;
      path = pathbuf;
    }
  }
  char *data = (path && *path) ? read_text_file(path) : 0;
  if(data) {
    int in_webhook = 0, enabled = 1;
    char *token = 0, *bind = 0;
    char *save = 0;
    for(char *line = strtok_r(data, "\n", &save); line; line = strtok_r(0, "\n", &save)) {
      char *s = trim_ws(line);
      if(!*s || *s == '#') continue;
      if(*s == '[') {
        in_webhook = !strcmp(s, "[webhook]");
        continue;
      }
      if(!in_webhook) continue;
      char *eq = strchr(s, '=');
      if(!eq) continue;
      *eq = 0;
      char *k = trim_ws(s);
      char *v = trim_ws(eq + 1);
      strip_toml_value(v);
      if(!strcmp(k, "token")) { free(token); token = xstrdup(v); }
      else if(!strcmp(k, "bind")) { free(bind); bind = xstrdup(v); }
      else if(!strcmp(k, "enabled")) enabled = strcmp(v, "false") != 0 && strcmp(v, "0") != 0;
    }
    if(enabled && token && *token) {
      const char *hp = (bind && *bind) ? bind : "127.0.0.1:7789";
      BUF u; bg(&u);
      if(!strncmp(hp, "0.0.0.0:", 8)) bf(&u, "http://127.0.0.1:%s/v1/notify", hp + 8);
      else if(!strncmp(hp, "[::]:", 5)) bf(&u, "http://127.0.0.1:%s/v1/notify", hp + 5);
      else bf(&u, "http://%s/v1/notify", hp);
      NOTIFY_URL = u.p;
      NOTIFY_TOKEN = token;
      token = 0;
    }
    free(token);
    free(bind);
    free(data);
  }
  free(pathbuf);
  if(NOTIFY_TOKEN) {
    fprintf(stderr, "soloua-web: turn-end notifications via %s (app %s)\n",
            NOTIFY_URL, NOTIFY_APP);
  } else if(NOTIFY == 1) {
    fprintf(stderr, "soloua-web: no Raemote webhook token found; notifications off\n");
  }
}

static void clean_clip(const char *in, char *out, size_t cap, size_t max) {
  size_t o = 0;
  int prev_space = 1, cut = 0;
  for(const unsigned char *s = (const unsigned char *)(in ? in : ""); *s; s++) {
    unsigned char c = *s;
    if(c < 32 || c == 127) c = ' ';
    if(c == ' ') {
      if(prev_space) continue;
      prev_space = 1;
    } else prev_space = 0;
    if(o + 4 >= cap || o >= max) { cut = 1; break; }
    out[o++] = (char)c;
  }
  while(o > 0 && out[o - 1] == ' ') o--;
  if(cut && o + 3 < cap) { out[o++] = '.'; out[o++] = '.'; out[o++] = '.'; }
  out[o] = 0;
}

static char *pane_basename(const char *path) {
  if(!path) return xstrdup("soloua");
  size_t n = strlen(path);
  while(n > 1 && path[n - 1] == '/') n--;
  size_t start = n;
  while(start > 0 && path[start - 1] != '/') start--;
  char *tmp = malloc(n - start + 1);
  if(!tmp) return xstrdup("soloua");
  memcpy(tmp, path + start, n - start);
  tmp[n - start] = 0;
  size_t cap = strlen(tmp) + 8;
  char *clean = malloc(cap);
  if(clean) clean_clip(tmp, clean, cap, 64);
  free(tmp);
  if(!clean || !*clean) {
    free(clean);
    return xstrdup("soloua");
  }
  return clean;
}

static size_t discard_response(char *ptr, size_t size, size_t nmemb, void *ud) {
  (void)ptr;
  (void)ud;
  return size * nmemb;
}

/* Runs in the fork child: local webhook POST, result ignored. */
static void post_webhook(const char *url, const char *token, const char *body) {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  CURL *curl = curl_easy_init();
  if(!curl) return;
  struct curl_slist *headers = 0;
  BUF auth; bg(&auth);
  bf(&auth, "Authorization: Bearer %s", token);
  headers = curl_slist_append(headers, "Content-Type: application/json");
  headers = curl_slist_append(headers, auth.p);
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_response);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1500L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 4000L);
  curl_easy_perform(curl);
  bfree(&auth);
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  curl_global_cleanup();
}

static void notify_turn_end(PANE *p, json_object *ev) {
  if(!NOTIFY_URL || !NOTIFY_TOKEN) return;
  double dur = GD(ev, "duration", 0.0);
  if(NOTIFY_MIN > 0 && dur < NOTIFY_MIN) return;
  const char *status = GS(ev, "status");
  const char *kind = "任务结束";
  if(status && !strcmp(status, "error")) kind = "任务出错";
  else if(status && !strcmp(status, "interrupted")) kind = "任务中断";
  char durstr[32];
  if(dur >= 60.0) snprintf(durstr, sizeof durstr, "%.1fm", dur / 60.0);
  else snprintf(durstr, sizeof durstr, "%.0fs", dur);
  char *project = pane_basename(p->workspace);
  char title[256];
  snprintf(title, sizeof title, "%s · soloua %s · %s", project, kind, durstr);
  free(project);
  char content[192];
  clean_clip(GS(ev, "reply"), content, sizeof content, 140);
  if(!content[0]) snprintf(content, sizeof content, "session ready");
  json_object *o = json_object_new_object();
  A(o, "title", S(title));
  A(o, "content", S(content));
  A(o, "app", S(NOTIFY_APP));
  A(o, "path", S("/"));
  if(NOTIFY_DEVICE && *NOTIFY_DEVICE) A(o, "device", S(NOTIFY_DEVICE));
  const char *body = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  if(fork() == 0) {
    int fd = open("/dev/null", O_WRONLY);
    if(fd >= 0) {
      dup2(fd, 1);
      dup2(fd, 2);
      if(fd > 2) close(fd);
    }
    post_webhook(NOTIFY_URL, NOTIFY_TOKEN, body ? body : "{}");
    _exit(0);
  }
  json_object_put(o);
}

/* ------------------------------------------------------------------------- */
/* Filesystem picker                                                         */

static int under_root(const char *path) {
  size_t n = strlen(ROOT_DIR);
  if(n == 1 && ROOT_DIR[0] == '/') return path[0] == '/';
  if(strncmp(path, ROOT_DIR, n) != 0) return 0;
  return path[n] == 0 || path[n] == '/';
}

static int hexval(int c) {
  if(c >= '0' && c <= '9') return c - '0';
  if(c >= 'a' && c <= 'f') return c - 'a' + 10;
  if(c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void url_decode(const char *s, char *out, size_t n) {
  size_t o = 0;
  for(; *s && o + 1 < n; s++) {
    if(*s == '%' && hexval((unsigned char)s[1]) >= 0 && hexval((unsigned char)s[2]) >= 0) {
      out[o++] = (char)(hexval((unsigned char)s[1]) * 16 + hexval((unsigned char)s[2]));
      s += 2;
    } else if(*s == '+') out[o++] = ' ';
    else out[o++] = *s;
  }
  out[o] = 0;
}

static int query_param(const char *query, const char *key, char *out, size_t n) {
  if(!query) return 0;
  size_t kl = strlen(key);
  const char *p = query;
  while(*p) {
    const char *amp = strchr(p, '&');
    size_t len = amp ? (size_t)(amp - p) : strlen(p);
    if(len > kl && !strncmp(p, key, kl) && p[kl] == '=') {
      char tmp[4096];
      size_t v = len - kl - 1;
      if(v >= sizeof tmp) v = sizeof tmp - 1;
      memcpy(tmp, p + kl + 1, v);
      tmp[v] = 0;
      url_decode(tmp, out, n);
      return 1;
    }
    if(!amp) break;
    p = amp + 1;
  }
  return 0;
}

typedef struct { char *name; int git, sessions; } DIRROW;

static int dirrow_cmp(const void *a, const void *b) {
  return strcmp(((const DIRROW *)a)->name, ((const DIRROW *)b)->name);
}

static void handle_fs(CONN *c, const char *query) {
  char req[4096];
  if(!query_param(query, "path", req, sizeof req) || !req[0])
    snprintf(req, sizeof req, "%s", ROOT_DIR);
  char resolved[PATH_MAX];
  if(!realpath(req, resolved)) {
    conn_error(c, 404, "path not found");
    return;
  }
  if(!is_dir(resolved)) {
    conn_error(c, 400, "not a directory");
    return;
  }
  if(!under_root(resolved)) {
    conn_error(c, 403, "outside root");
    return;
  }
  char parent[PATH_MAX] = "";
  if(strcmp(resolved, ROOT_DIR) != 0) {
    snprintf(parent, sizeof parent, "%s", resolved);
    char *slash = strrchr(parent, '/');
    if(slash) {
      if(slash == parent) slash[1] = 0;
      else *slash = 0;
    }
    if(!under_root(parent)) parent[0] = 0;
  }
  DIRROW *rows = 0;
  size_t n = 0, cap = 0;
  DIR *d = opendir(resolved);
  if(d) {
    struct dirent *e;
    while((e = readdir(d))) {
      if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      char *full = join_path(resolved, e->d_name);
      int ok = is_dir(full);
      if(ok) {
        if(n == cap) {
          cap = cap ? cap * 2 : 32;
          rows = xrealloc(rows, cap * sizeof *rows);
        }
        rows[n].name = xstrdup(e->d_name);
        char *g = join_path(full, ".git");
        rows[n].git = access(g, F_OK) == 0;
        free(g);
        char *s = join_path(full, ".soloua_sessions");
        rows[n].sessions = access(s, F_OK) == 0;
        free(s);
        n++;
      }
      free(full);
    }
    closedir(d);
  }
  if(n > 1) qsort(rows, n, sizeof *rows, dirrow_cmp);
  json_object *out = json_object_new_object();
  A(out, "root", S(ROOT_DIR));
  A(out, "path", S(resolved));
  A(out, "parent", parent[0] ? S(parent) : NULL);
  json_object *arr = json_object_new_array();
  for(size_t i = 0; i < n; i++) {
    json_object *row = json_object_new_object();
    A(row, "name", S(rows[i].name));
    A(row, "git", B(rows[i].git ? 1 : 0));
    A(row, "sessions", B(rows[i].sessions ? 1 : 0));
    json_object_array_add(arr, row);
    free(rows[i].name);
  }
  free(rows);
  A(out, "dirs", arr);
  const char *j = json_object_to_json_string_ext(out, JSON_C_TO_STRING_PLAIN);
  conn_json(c, 200, j);
  json_object_put(out);
}

/* ------------------------------------------------------------------------- */
/* HTTP routing                                                              */

/* Matches a whitelist entry where '*' stands for any run of characters, so a
   proxy with a dynamic hostname can be named with a host wildcard. */
static int glob_match(const char *pat, const char *s) {
  for(; *pat; pat++, s++) {
    if(*pat == '*') {
      while(pat[1] == '*') pat++;
      if(!pat[1]) return 1;
      for(; *s; s++)
        if(glob_match(pat + 1, s)) return 1;
      return 0;
    }
    if(*s != *pat) return 0;
  }
  return *s == 0;
}

static int host_ok(const char *host) {
  if(!host) return 0;
  char want[64];
  snprintf(want, sizeof want, "127.0.0.1:%d", PORT);
  if(!strcmp(host, want)) return 1;
  snprintf(want, sizeof want, "localhost:%d", PORT);
  if(!strcmp(host, want)) return 1;
  for(int i = 0; i < N_PUBLIC; i++)
    if(glob_match(PUBLIC_HOST[i], host)) return 1;
  return 0;
}

static int origin_ok(const char *origin) {
  if(!origin || !*origin) return 1; /* same-origin GETs may omit Origin */
  char want[64];
  snprintf(want, sizeof want, "http://127.0.0.1:%d", PORT);
  if(!strcmp(origin, want)) return 1;
  snprintf(want, sizeof want, "http://localhost:%d", PORT);
  if(!strcmp(origin, want)) return 1;
  for(int i = 0; i < N_PUBLIC; i++)
    if(glob_match(PUBLIC_ORIGIN[i], origin)) return 1;
  return 0;
}

/* Accepts "https://host[:port]" (trailing slash/path allowed) and whitelists
   that host for Host and that scheme+host for Origin. Ports and host labels may
   contain '*' wildcards. */
static int add_public_url(const char *url) {
  if(!url || !*url) return -1;
  const char *scheme_end = strstr(url, "://");
  if(!scheme_end || scheme_end == url) return -1;
  const char *host = scheme_end + 3;
  size_t host_len = strcspn(host, "/");
  if(!host_len) return -1;
  if(N_PUBLIC >= MAX_PUBLIC) return -1;
  size_t pre = (size_t)(host - url) + host_len;
  char *orig = malloc(pre + 1);
  char *h = malloc(host_len + 1);
  if(!orig || !h) {
    free(orig);
    free(h);
    return -1;
  }
  memcpy(orig, url, pre);
  orig[pre] = 0;
  memcpy(h, host, host_len);
  h[host_len] = 0;
  PUBLIC_ORIGIN[N_PUBLIC] = orig;
  PUBLIC_HOST[N_PUBLIC] = h;
  N_PUBLIC++;
  return 0;
}

static int sid_ok(const char *sid) {
  if(!sid || !*sid) return 1;
  if(strlen(sid) > 96) return 0;
  if(strstr(sid, "..") || strchr(sid, '/') || strchr(sid, '\\')) return 0;
  return 1;
}

static void serve_static(CONN *c, const char *path) {
  const char *file = 0, *ctype = 0;
  if(!strcmp(path, "/") || !strcmp(path, "/index.html")) {
    file = "index.html";
    ctype = "text/html; charset=utf-8";
  } else if(!strcmp(path, "/app.js")) {
    file = "app.js";
    ctype = "application/javascript; charset=utf-8";
  } else if(!strcmp(path, "/style.css")) {
    file = "style.css";
    ctype = "text/css; charset=utf-8";
  }
  if(!file) {
    conn_error(c, 404, "not found");
    return;
  }
  char *full = join_path(WEB_ROOT, file);
  size_t len = 0;
  char *body = read_file(full, &len);
  free(full);
  if(!body) {
    conn_error(c, 404, "asset missing");
    return;
  }
  conn_respond(c, 200, ctype, body, len);
  free(body);
}

static json_object *parse_body(const char *body, size_t len) {
  if(!body || !len) return 0;
  char *tmp = malloc(len + 1);
  if(!tmp) return 0;
  memcpy(tmp, body, len);
  tmp[len] = 0;
  json_object *o = json_tokener_parse(tmp);
  free(tmp);
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    return 0;
  }
  return o;
}

static void handle_panes_list(CONN *c) {
  json_object *out = json_object_new_object();
  json_object *arr = json_object_new_array();
  for(PANE *p = PANES; p; p = p->next) {
    json_object *row = json_object_new_object();
    A(row, "id", S(p->id));
    A(row, "workspace", S(p->workspace));
    A(row, "alive", B(pane_alive(p) ? 1 : 0));
    A(row, "busy", B((p->busy || p->head) ? 1 : 0));
    json_object_array_add(arr, row);
  }
  A(out, "panes", arr);
  const char *j = json_object_to_json_string_ext(out, JSON_C_TO_STRING_PLAIN);
  conn_json(c, 200, j);
  json_object_put(out);
}

static void handle_pane_create(CONN *c, const char *body, size_t len) {
  json_object *req = parse_body(body, len);
  const char *path = GS(req, "path");
  const char *sid = GS(req, "session_id");
  if(!path || !*path || !sid_ok(sid)) {
    conn_error(c, 400, "bad request");
    json_object_put(req);
    return;
  }
  char resolved[PATH_MAX];
  if(!realpath(path, resolved)) {
    conn_error(c, 404, "path not found");
    json_object_put(req);
    return;
  }
  if(!is_dir(resolved)) {
    conn_error(c, 400, "not a directory");
    json_object_put(req);
    return;
  }
  if(!under_root(resolved)) {
    conn_error(c, 403, "outside root");
    json_object_put(req);
    return;
  }
  char sidbuf[128] = "";
  if(sid && *sid) {
    snprintf(sidbuf, sizeof sidbuf, "%s", sid);
    if(!sid_ok(sidbuf)) {
      conn_error(c, 400, "bad session id");
      json_object_put(req);
      return;
    }
  }
  json_object_put(req);
  int panes = 0;
  for(PANE *p = PANES; p; p = p->next) panes++;
  if(panes >= MAX_PANES) {
    conn_error(c, 400, "too many panes");
    return;
  }
  if(!pane_spawn(c, resolved, sidbuf)) conn_error(c, 500, "cannot spawn engine worker");
}

static void handle_pane_action(CONN *c, const char *method, const char *id, const char *action,
                               const char *body, size_t len) {
  PANE *p = pane_find(id);
  if(!p) {
    conn_error(c, 404, "no such pane");
    return;
  }
  int is_post = !strcmp(method, "POST");
  if(!strcmp(action, "events")) {
    if(!strcmp(method, "GET")) {
      if(!pane_alive(p)) {
        conn_error(c, 410, "pane exited");
        return;
      }
      const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "Transfer-Encoding: chunked\r\n"
        "X-Accel-Buffering: no\r\n\r\n";
      conn_append(c, hdr, strlen(hdr));
      c->sse = 1;
      conn_append(c, "retry: 2000\n\n", 14);
      c->pane = p;
      c->pinged = time(0);
      return;
    }
    conn_error(c, 405, "method not allowed");
    return;
  }
  if(!is_post) {
    conn_error(c, 405, "method not allowed");
    return;
  }
  if(!strcmp(action, "cancel")) {
    if(pane_alive(p)) kill(p->pid, SIGUSR1);
    conn_json(c, 200, "{\"ok\":true}");
    return;
  }
  if(!strcmp(action, "close")) {
    pane_kill(p, "pane closed");
    conn_json(c, 200, "{\"ok\":true}");
    return;
  }
  if(!strcmp(action, "send")) {
    json_object *req = parse_body(body, len);
    const char *text = GS(req, "text");
    if(!text) {
      conn_error(c, 400, "bad request");
      json_object_put(req);
      return;
    }
    if(!pane_alive(p)) {
      conn_error(c, 502, "engine exited");
      json_object_put(req);
      return;
    }
    json_object *cmd = json_object_new_object();
    A(cmd, "cmd", S("send"));
    A(cmd, "text", S(text));
    json_object_put(req);
    /* Answer right away: a turn can run for minutes and reverse proxies time
       out waiting for response headers. The outcome streams as turn_end. */
    pane_enqueue(p, 0, cmd);
    conn_json(c, 200, "{\"queued\":true}");
    return;
  }
  if(!strcmp(action, "op")) {
    json_object *req = parse_body(body, len);
    const char *op = GS(req, "op");
    if(!op || !*op) {
      conn_error(c, 400, "missing op");
      json_object_put(req);
      return;
    }
    json_object *cmd = json_object_new_object();
    A(cmd, "cmd", S("op"));
    A(cmd, "op", S(op));
    json_object *args = G(req, "args");
    if(args && json_object_get_type(args) == json_type_object)
      A(cmd, "args", json_object_get(args));
    json_object_put(req);
    pane_enqueue(p, c, cmd);
    return;
  }
  conn_error(c, 404, "unknown pane action");
}

static void dispatch(CONN *c, const char *method, const char *target,
                     const char *body, size_t len, const char *host,
                     const char *origin, const char *htoken) {
  if(!host_ok(host)) {
    conn_error(c, 403, "bad host");
    return;
  }
  if(!origin_ok(origin)) {
    conn_error(c, 403, "bad origin");
    return;
  }
  char path[2048], query[2048] = "";
  const char *q = strchr(target, '?');
  if(q) {
    size_t n = (size_t)(q - target);
    if(n >= sizeof path) n = sizeof path - 1;
    memcpy(path, target, n);
    path[n] = 0;
    snprintf(query, sizeof query, "%s", q + 1);
  } else {
    snprintf(path, sizeof path, "%s", target);
  }
  int is_get = !strcmp(method, "GET");
  int is_post = !strcmp(method, "POST");
  if(strncmp(path, "/api/", 5) != 0) {
    if(!is_get) {
      conn_error(c, 405, "method not allowed");
      return;
    }
    serve_static(c, path);
    return;
  }
  /* All API routes require the startup token: header or ?token= (for SSE). */
  int authed = htoken && TOKEN && !strcmp(htoken, TOKEN);
  if(!authed && query[0]) {
    char qt[128];
    if(query_param(query, "token", qt, sizeof qt) && TOKEN && !strcmp(qt, TOKEN)) authed = 1;
  }
  if(!authed) {
    conn_error(c, 401, "unauthorized");
    return;
  }
  if(!strcmp(path, "/api/info")) {
    json_object *out = json_object_new_object();
    A(out, "root", S(ROOT_DIR));
    A(out, "version", S(SOLOUA_VERSION));
    const char *j = json_object_to_json_string_ext(out, JSON_C_TO_STRING_PLAIN);
    conn_json(c, 200, j);
    json_object_put(out);
    return;
  }
  if(!strcmp(path, "/api/fs")) {
    if(!is_get) {
      conn_error(c, 405, "method not allowed");
      return;
    }
    handle_fs(c, query);
    return;
  }
  if(!strcmp(path, "/api/panes")) {
    if(is_get) handle_panes_list(c);
    else if(is_post) handle_pane_create(c, body, len);
    else conn_error(c, 405, "method not allowed");
    return;
  }
  if(!strncmp(path, "/api/panes/", 11)) {
    const char *rest = path + 11;
    const char *slash = strchr(rest, '/');
    if(!slash || slash == rest || !slash[1]) {
      conn_error(c, 404, "not found");
      return;
    }
    char id[16];
    size_t n = (size_t)(slash - rest);
    if(n >= sizeof id) n = sizeof id - 1;
    memcpy(id, rest, n);
    id[n] = 0;
    handle_pane_action(c, method, id, slash + 1, body, len);
    return;
  }
  conn_error(c, 404, "not found");
}

static void conn_try_dispatch(CONN *c) {
  if(c->dispatched) return;
  char *s = c->in.p;
  if(!s) return;
  char *end = strstr(s, "\r\n\r\n");
  if(!end) {
    if(c->in.n > MAX_HEADER) {
      c->dispatched = 1;
      conn_error(c, 413, "headers too large");
    }
    return;
  }
  size_t hdr_len = (size_t)(end - s) + 4;
  /* Request line. */
  char method[16] = "", target[2048] = "";
  const char *sp1 = strchr(s, ' ');
  if(!sp1) {
    c->dispatched = 1;
    conn_error(c, 400, "bad request");
    return;
  }
  size_t mlen = (size_t)(sp1 - s);
  if(mlen >= sizeof method) mlen = sizeof method - 1;
  memcpy(method, s, mlen);
  const char *sp2 = strchr(sp1 + 1, ' ');
  if(!sp2) {
    c->dispatched = 1;
    conn_error(c, 400, "bad request");
    return;
  }
  size_t tlen = (size_t)(sp2 - (sp1 + 1));
  if(tlen >= sizeof target) tlen = sizeof target - 1;
  memcpy(target, sp1 + 1, tlen);
  /* Headers of interest. */
  char host[256] = "", origin[256] = "", htoken[256] = "";
  size_t clen = 0;
  const char *p = strstr(s, "\r\n") + 2;
  while(p < end) {
    const char *eol = strstr(p, "\r\n");
    if(!eol || eol > end) break;
    size_t hl = (size_t)(eol - p);
    const char *v = 0;
    size_t vlen = 0;
    if(hl > 5 && !strncasecmp(p, "host:", 5)) { v = p + 5; vlen = hl - 5; snprintf(host, sizeof host, "%.*s", (int)vlen, v); }
    else if(hl > 7 && !strncasecmp(p, "origin:", 7)) { v = p + 7; vlen = hl - 7; snprintf(origin, sizeof origin, "%.*s", (int)vlen, v); }
    else if(hl > 14 && !strncasecmp(p, "x-soloua-token:", 15)) { v = p + 15; vlen = hl - 15; snprintf(htoken, sizeof htoken, "%.*s", (int)vlen, v); }
    else if(hl > 15 && !strncasecmp(p, "content-length:", 15)) {
      char num[32];
      size_t n = hl - 15;
      if(n >= sizeof num) n = sizeof num - 1;
      memcpy(num, p + 15, n);
      num[n] = 0;
      long l = atol(num);
      clen = l > 0 ? (size_t)l : 0;
    }
    p = eol + 2;
  }
  /* Trim leading spaces in captured header values. */
  const char *vals[] = { host, origin, htoken };
  for(int i = 0; i < 3; i++) {
    char *v = (char *)vals[i];
    size_t k = 0;
    while(v[k] == ' ' || v[k] == '\t') k++;
    if(k) memmove(v, v + k, strlen(v + k) + 1);
    size_t l = strlen(v);
    while(l && (v[l - 1] == ' ' || v[l - 1] == '\t')) v[--l] = 0;
  }
  if(clen > MAX_REQUEST) {
    c->dispatched = 1;
    conn_error(c, 413, "request too large");
    return;
  }
  if(c->in.n < hdr_len + clen) return; /* body incomplete */
  const char *body = c->in.p + hdr_len;
  c->dispatched = 1;
  dispatch(c, method, target, body, clen, host, origin, htoken);
}

/* ------------------------------------------------------------------------- */
/* Main loop                                                                 */

/* kind: 0 listen, 1 connection, 2 worker read pipe, 3 worker write pipe */

static void conn_read(CONN *c) {
  char buf[16384];
  for(;;) {
    ssize_t n = read(c->fd, buf, sizeof buf);
    if(n > 0) {
      if(c->in.n + (size_t)n > MAX_REQUEST + MAX_HEADER) {
        c->dead = 1;
        return;
      }
      ba(&c->in, buf, (size_t)n);
      if(c->sse) continue; /* ignore anything the browser sends on SSE */
      conn_try_dispatch(c);
      continue;
    }
    if(n == 0) {
      c->dead = 1;
      return;
    }
    if(errno == EINTR) continue;
    if(errno == EAGAIN || errno == EWOULDBLOCK) break;
    c->dead = 1;
    return;
  }
}

static void conn_write(CONN *c) {
  while(c->out.n > 0) {
    ssize_t w = write(c->fd, c->out.p, c->out.n);
    if(w > 0) {
      memmove(c->out.p, c->out.p + w, c->out.n - (size_t)w);
      c->out.n -= (size_t)w;
      c->out.p[c->out.n] = 0;
      continue;
    }
    if(w < 0 && errno == EINTR) continue;
    if(w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    c->dead = 1;
    return;
  }
  if(c->close_after) c->dead = 1;
}

static void loop(int listen_fd) {
  while(!STOP) {
    size_t nc = 0, np = 0;
    for(CONN *c = CONNS; c; c = c->next) nc++;
    for(PANE *p = PANES; p; p = p->next) np++;
    size_t cap = 1 + nc + np * 2;
    struct pollfd *pf = calloc(cap, sizeof *pf);
    int *kind = calloc(cap, sizeof *kind);
    if(!pf || !kind) {
      free(pf);
      free(kind);
      break;
    }
    size_t nw = 0;
    pf[nw].fd = listen_fd;
    pf[nw].events = POLLIN;
    kind[nw] = 0;
    nw++;
    for(CONN *c = CONNS; c; c = c->next) {
      if(c->dead) continue;
      short ev = 0;
      if(!c->dispatched || c->sse) ev |= POLLIN;
      if(c->out.n > 0) ev |= POLLOUT;
      if(!ev) ev = POLLIN;
      pf[nw].fd = c->fd;
      pf[nw].events = ev;
      kind[nw] = 1;
      nw++;
    }
    for(PANE *p = PANES; p; p = p->next) {
      if(!pane_alive(p)) continue;
      pf[nw].fd = p->from_child;
      pf[nw].events = POLLIN;
      kind[nw] = 2;
      nw++;
      if(p->out.n > 0) {
        pf[nw].fd = p->to_child;
        pf[nw].events = POLLOUT;
        kind[nw] = 3;
        nw++;
      }
    }
    poll(pf, (nfds_t)nw, 200);
    time_t now = time(0);
    for(CONN *c = CONNS; c; c = c->next) {
      if(!c->sse || c->dead || now - c->pinged < SSE_PING_SECONDS) continue;
      /* Comment line keeps proxies and idle timers from dropping the stream. */
      conn_append(c, ": ping\n\n", 8);
      c->pinged = now;
    }
    for(size_t i = 0; i < nw; i++) {
      short re = pf[i].revents;
      if(!re) continue;
      if(kind[i] == 0) {
        for(;;) {
          int fd = accept(listen_fd, 0, 0);
          if(fd < 0) break;
          if(nc >= MAX_CONNS) {
            close(fd);
            break;
          }
          set_nonblock(fd);
          conn_new(fd);
          nc++;
        }
      } else if(kind[i] == 1) {
        CONN *c = conn_find(pf[i].fd);
        if(!c) continue;
        if(re & (POLLIN | POLLHUP | POLLERR)) conn_read(c);
        if(c->dead) continue;
        if(re & POLLOUT) conn_write(c);
      } else {
        PANE *p = pane_by_fd(pf[i].fd, kind[i] == 3);
        if(!p) continue;
        if(kind[i] == 2) pane_read(p);
        else pane_flush(p);
      }
    }
    free(pf);
    free(kind);
    /* Drop panes that never started (failed attach/open), then reap. */
    PANE **pq = &PANES;
    while(*pq) {
      PANE *p = *pq;
      if(p->state == PANE_FAILED) {
        *pq = p->next;
        pane_free(p);
      } else pq = &p->next;
    }
    /* Close dead connections and reap workers. */
    CONN **pp = &CONNS;
    while(*pp) {
      CONN *c = *pp;
      if(c->dead) {
        *pp = c->next;
        conn_forget(c);
        if(c->fd >= 0) close(c->fd);
        bfree(&c->in);
        bfree(&c->out);
        free(c);
      } else pp = &c->next;
    }
    int st;
    while(waitpid(-1, &st, WNOHANG) > 0) {}
  }
}

/* ------------------------------------------------------------------------- */
/* Startup                                                                   */

static void usage(void) {
  puts("usage: soloua-web [--port N] [--root DIR] [--web-root DIR] [--config FILE] [--token T]");
  puts("                    [--public-url URL]...");
  puts("");
  puts("  --port N       listen port on 127.0.0.1 (default 8787, 0 picks a free port)");
  puts("  --root DIR     filesystem picker root (default $HOME)");
  puts("  --web-root DIR directory holding index.html/app.js/style.css");
  puts("  --config FILE  soloua config file passed to engine workers");
  puts("  --token T      access token (default: random, printed at startup)");
  puts("  --public-url U reverse-proxy URL in front of us, e.g. https://me.example");
  puts("                 (repeatable; whitelists its Host and Origin headers;");
  puts("                 host and port may use '*' wildcards, e.g. https://*.example:*");
  puts("  --notify-raemote   push a Raemote notification on turn end (default: auto");
  puts("                     when ~/.raemote/config.toml has a webhook token);");
  puts("                     tap opens the catalog app, default 'soloua', path '/'");
  puts("  --no-notify-raemote  disable turn-end notifications");
  puts("  --notify-device D  send only to one Raemote device (default: all)");
  puts("  --notify-app A     Raemote catalog app opened on tap (default: soloua)");
  puts("  --notify-min S     skip turns shorter than S seconds (default: 8)");
  puts("");
  puts("Prints the http://127.0.0.1:PORT/ URL and the access token; open the URL");
  puts("in a browser and enter the token when prompted.");
}

static char *random_token(void) {
  unsigned char raw[16];
  char *hex = malloc(sizeof raw * 2 + 1);
  if(!hex) return 0;
  FILE *f = fopen("/dev/urandom", "rb");
  size_t got = f ? fread(raw, 1, sizeof raw, f) : 0;
  if(f) fclose(f);
  if(got != sizeof raw) {
    unsigned long long seed = (unsigned long long)time(0) ^ ((unsigned long long)getpid() << 17);
    for(size_t i = 0; i < sizeof raw; i++) {
      seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
      raw[i] = (unsigned char)(seed >> 33);
    }
  }
  static const char digits[] = "0123456789abcdef";
  for(size_t i = 0; i < sizeof raw; i++) {
    hex[i * 2] = digits[raw[i] >> 4];
    hex[i * 2 + 1] = digits[raw[i] & 15];
  }
  hex[sizeof raw * 2] = 0;
  return hex;
}

static int resolve_dirs(const char *root_arg, const char *web_arg) {
  char buf[PATH_MAX];
  const char *root = root_arg;
  if(!root || !*root) root = getenv("HOME");
  if(!root || !*root) root = ".";
  if(!realpath(root, buf)) {
    fprintf(stderr, "soloua-web: bad root %s\n", root);
    return -1;
  }
  if(!is_dir(buf)) {
    fprintf(stderr, "soloua-web: root is not a directory: %s\n", buf);
    return -1;
  }
  ROOT_DIR = xstrdup(buf);
  const char *web = web_arg;
  if(!web || !*web) web = getenv("SOLOUA_WEB_ROOT");
  const char *cands[2] = { 0, 0 };
  BUF a; bg(&a);
  char *exe_dir = strdup(SELF_EXE ? SELF_EXE : ".");
  if(exe_dir) {
    char *slash = strrchr(exe_dir, '/');
    if(slash) *slash = 0;
    else {
      free(exe_dir);
      exe_dir = xstrdup(".");
    }
  }
  char *c1 = join_path(exe_dir ? exe_dir : ".", "web");
  char *c2 = join_path(exe_dir ? exe_dir : ".", "../share/soloua/web");
  free(exe_dir);
  cands[0] = web && *web ? web : c1;
  if(web && *web) {
    if(realpath(cands[0], buf) && is_dir(buf)) {
      WEB_ROOT = xstrdup(buf);
    }
  } else {
    if(realpath(c1, buf) && is_dir(buf)) WEB_ROOT = xstrdup(buf);
    else if(realpath(c2, buf) && is_dir(buf)) WEB_ROOT = xstrdup(buf);
  }
  bfree(&a);
  free(c1);
  free(c2);
  if(!WEB_ROOT) {
    fprintf(stderr, "soloua-web: no web assets found (use --web-root)\n");
    return -1;
  }
  return 0;
}

int web_broker_main(int argc, char **argv) {
  int port = 8787;
  const char *root = 0, *webroot = 0, *token_arg = 0;
  for(int i = 1; i < argc; i++) {
    if(!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
    else if(!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
    else if(!strcmp(argv[i], "--web-root") && i + 1 < argc) webroot = argv[++i];
    else if(!strcmp(argv[i], "--config") && i + 1 < argc) CONFIG_FILE = argv[++i];
    else if(!strcmp(argv[i], "--token") && i + 1 < argc) token_arg = argv[++i];
    else if(!strcmp(argv[i], "--public-url") && i + 1 < argc) {
      if(add_public_url(argv[++i]) != 0) {
        fprintf(stderr, "soloua-web: bad --public-url (want https://host[:port])\n");
        return 2;
      }
    }
    else if(!strcmp(argv[i], "--notify-raemote")) NOTIFY = 1;
    else if(!strcmp(argv[i], "--no-notify-raemote")) NOTIFY = 0;
    else if(!strcmp(argv[i], "--notify-device") && i + 1 < argc) NOTIFY_DEVICE = argv[++i];
    else if(!strcmp(argv[i], "--notify-app") && i + 1 < argc) NOTIFY_APP = argv[++i];
    else if(!strcmp(argv[i], "--notify-min") && i + 1 < argc) NOTIFY_MIN = atof(argv[++i]);
    else if(!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      usage();
      return 0;
    } else {
      fprintf(stderr, "soloua-web: unknown argument %s\n", argv[i]);
      usage();
      return 2;
    }
  }
  SELF_EXE = resolve_self(argv[0]);
  if(resolve_dirs(root, webroot) != 0) return 2;
  TOKEN = token_arg && *token_arg ? xstrdup(token_arg) : random_token();
  if(!TOKEN) return 2;
  load_raemote_notify();

  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_stop;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, 0);
  sigaction(SIGTERM, &sa, 0);

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if(fd < 0) {
    perror("soloua-web: socket");
    return 2;
  }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons((uint16_t)port);
  if(bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(fd, 64) != 0) {
    perror("soloua-web: bind");
    close(fd);
    return 2;
  }
  socklen_t alen = sizeof addr;
  if(getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
    perror("soloua-web: getsockname");
    close(fd);
    return 2;
  }
  PORT = ntohs(addr.sin_port);
  set_nonblock(fd);
  char line[256];
  snprintf(line, sizeof line, "soloua-web %s: listening on http://127.0.0.1:%d/\n",
           SOLOUA_VERSION, PORT);
  fd_write_all(1, line, strlen(line));
  snprintf(line, sizeof line, "soloua-web: access token: %s\n", TOKEN);
  fd_write_all(1, line, strlen(line));
  for(int i = 0; i < N_PUBLIC; i++) {
    snprintf(line, sizeof line, "soloua-web: public URL %s/\n",
             PUBLIC_ORIGIN[i]);
    fd_write_all(1, line, strlen(line));
  }
  loop(fd);
  close(fd);

  while(PANES) pane_kill(PANES, "server stopped");
  int st;
  while(waitpid(-1, &st, 0) > 0) {}
  while(CONNS) conn_close(CONNS);
  free(SELF_EXE);
  free(ROOT_DIR);
  free(WEB_ROOT);
  free(TOKEN);
  for(int i = 0; i < N_PUBLIC; i++) {
    free((void *)PUBLIC_HOST[i]);
    free((void *)PUBLIC_ORIGIN[i]);
  }
  return 0;
}

int main(int argc, char **argv) {
  if(argc >= 2 && !strcmp(argv[1], "--plugin-worker"))
    return soloua_plugin_worker(argc, argv);
  if(argc >= 2 && !strcmp(argv[1], "--engine-worker"))
    return web_worker_main(argc, argv);
  return web_broker_main(argc, argv);
}
