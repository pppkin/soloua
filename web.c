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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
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
#define EVLOG_MAX 256
#define EVLOG_BYTES (2 * 1024 * 1024)

typedef struct conn CONN;
typedef struct pane PANE;
typedef struct cmd CMD;

struct cmd {
  int id;
  int send;
  int announce;  /* queued send: emit user_message when it starts */
  char *op;
  char *text;    /* queued send text, for /state and unqueue */
  int images;    /* image count of a queued send */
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

/* One engine event kept for SSE replay; the ring holds the newest events. */
typedef struct {
  long long seq;
  char *line;
  size_t len;
} EVLOG;

struct pane {
  char id[8];
  char *workspace;
  char session_id[128];
  pid_t pid;
  int to_child, from_child;
  PANE_STATE state;
  int busy;
  CMD *cur, *head, *tail;
  CONN *ready_waiter;
  BUF in;  /* partial line from the worker */
  BUF out; /* pending command bytes for the worker */
  BUF live_text, live_reason; /* current streaming reply not yet saved */
  char *last_status;  /* last status result for busy-page snapshots */
  char *last_context; /* last context result for busy-page snapshots */
  long long seq;      /* newest event sequence number */
  EVLOG *ev;          /* replay ring, oldest first from ev_head */
  size_t ev_cap, ev_len, ev_head, ev_bytes;
  long long ev_oldest; /* seq of the oldest event still in the ring */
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

static int sid_ok(const char *sid);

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

/* True while a turn is running or queued: the worker is (or will be) inside
   soloua_send() and cannot answer ops until the turn ends. */
static int pane_streaming(const PANE *p) {
  if(!p) return 0;
  if(p->busy && p->cur && p->cur->send) return 1;
  for(CMD *k = p->head; k; k = k->next)
    if(k->send) return 1;
  return 0;
}

static void pane_log_event(PANE *p, long long seq, const char *line, size_t len) {
  if(len > EVLOG_BYTES / 2) {
    /* Too large to replay: drop the ring so clients fall back to a snapshot. */
    for(size_t i = 0; i < p->ev_len; i++)
      free(p->ev[(p->ev_head + i) % p->ev_cap].line);
    p->ev_len = p->ev_bytes = 0;
    p->ev_head = 0;
    p->ev_oldest = seq + 1;
    return;
  }
  while(p->ev_len && (p->ev_len >= EVLOG_MAX || p->ev_bytes + len > EVLOG_BYTES)) {
    EVLOG *e = &p->ev[p->ev_head];
    p->ev_bytes -= e->len;
    free(e->line);
    p->ev_head = (p->ev_head + 1) % p->ev_cap;
    p->ev_len--;
    p->ev_oldest++;
  }
  if(p->ev_len == p->ev_cap) {
    size_t ncap = p->ev_cap ? p->ev_cap * 2 : 32;
    if(ncap > EVLOG_MAX) ncap = EVLOG_MAX;
    EVLOG *ne = calloc(ncap, sizeof *ne);
    if(!ne) {
      p->ev_oldest = seq + 1;
      return;
    }
    for(size_t i = 0; i < p->ev_len; i++)
      ne[i] = p->ev[(p->ev_head + i) % p->ev_cap];
    free(p->ev);
    p->ev = ne;
    p->ev_cap = ncap;
    p->ev_head = 0;
  }
  if(!p->ev_len) p->ev_oldest = seq;
  EVLOG *e = &p->ev[(p->ev_head + p->ev_len) % p->ev_cap];
  e->seq = seq;
  e->len = len;
  e->line = malloc(len + 1);
  if(!e->line) {
    p->ev_oldest = seq + 1;
    return;
  }
  memcpy(e->line, line, len);
  e->line[len] = 0;
  p->ev_len++;
  p->ev_bytes += len;
}

/* SSE frame with the sequence number as its id, so the browser's
   Last-Event-ID and reconnect logic resume exactly where it left off. */
static void conn_send_event(CONN *c, long long seq, const char *line) {
  BUF b; bg(&b);
  bf(&b, "id: %lld\ndata: %s\n\n", seq, line);
  conn_append(c, b.p, b.n);
  bfree(&b);
}

/* Multiplexed stream frame: names the pane and its event seq in the payload,
   so one browser connection carries every pane. */
static void conn_send_mux_event(CONN *c, const char *pane_id, long long seq, const char *line) {
  BUF b; bg(&b);
  bf(&b, "data: {\"pane\":\"%s\",\"seq\":%lld,\"ev\":%s}\n\n", pane_id, seq, line);
  conn_append(c, b.p, b.n);
  bfree(&b);
}

static void pane_broadcast_event(PANE *p, const char *line) {
  long long seq = ++p->seq;
  pane_log_event(p, seq, line, strlen(line));
  for(CONN *k = CONNS; k; k = k->next) {
    if(!k->sse) continue;
    if(k->pane == p) conn_send_event(k, seq, line);
    else if(!k->pane) conn_send_mux_event(k, p->id, seq, line);
  }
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
  free(c->op);
  free(c->text);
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
  long long seq = ++p->seq;
  for(CONN *k = CONNS; k; k = k->next) {
    if(!k->sse) continue;
    if(k->pane == p) {
      conn_send_event(k, seq, line ? line : "{}");
      k->close_after = 1;
    } else if(!k->pane) {
      conn_send_mux_event(k, p->id, seq, line ? line : "{}");
    }
  }
  json_object_put(ev);
}

static int pane_send_count(const PANE *p) {
  int n = 0;
  for(const CMD *k = p ? p->head : 0; k; k = k->next)
    if(k->send) n++;
  return n;
}

static json_object *pane_queued_json(const PANE *p) {
  json_object *arr = json_object_new_array();
  for(const CMD *k = p ? p->head : 0; k; k = k->next) {
    if(!k->send) continue;
    json_object *o = json_object_new_object();
    A(o, "text", S(k->text ? k->text : ""));
    A(o, "images", N(k->images));
    json_object_array_add(arr, o);
  }
  return arr;
}

static void pane_pump(PANE *p) {
  while(p->state == PANE_READY && !p->busy && p->head) {
    CMD *c = p->head;
    p->head = c->next;
    if(!p->head) p->tail = 0;
    c->next = 0;
    p->cur = c;
    p->busy = 1;
    if(c->send && c->announce) {
      c->announce = 0;
      json_object *ev = json_object_new_object();
      A(ev, "type", S("user_message"));
      A(ev, "text", S(c->text ? c->text : ""));
      A(ev, "images", N(c->images));
      A(ev, "queued", N(pane_send_count(p)));
      const char *j = json_object_to_json_string_ext(ev, JSON_C_TO_STRING_PLAIN);
      if(j) pane_broadcast_event(p, j);
      json_object_put(ev);
    }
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
  const char *kind = GS(cmd, "cmd");
  const char *op = GS(cmd, "op");
  c->send = kind && !strcmp(kind, "send");
  if(c->send) {
    const char *t = GS(cmd, "text");
    c->text = xstrdup(t ? t : "");
    json_object *imgs = G(cmd, "images");
    if(imgs && json_object_get_type(imgs) == json_type_array)
      c->images = (int)json_object_array_length(imgs);
  }
  if(op) c->op = xstrdup(op);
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
  /* A send that did not start right away waits in the queue and announces
     itself with a user_message event when its turn begins. */
  if(c->send && p->cur != c) c->announce = 1;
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
    kill(-pid, SIGTERM);
    kill(pid, SIGTERM);
    waitpid_nointr(pid, 0, 0);
    return 0;
  }
  snprintf(p->id, sizeof p->id, "p%d", NEXT_PANE++);
  p->workspace = xstrdup(workspace);
  if(sid && *sid) snprintf(p->session_id, sizeof p->session_id, "%s", sid);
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
        A(r, "session_id", S(p->session_id));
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
      int robject = result && json_object_get_type(result) == json_type_object;
      int ok = GB(o, "ok", 0);
      const char *rj = 0;
      if(robject) {
        const char *rsid = GS(result, "session_id");
        if(rsid && sid_ok(rsid)) snprintf(p->session_id, sizeof p->session_id, "%s", rsid);
      }
      if(ok && c->op) {
        if(!strcmp(c->op, "status") && robject) {
          free(p->last_status);
          p->last_status = xstrdup(json_object_to_json_string_ext(result, JSON_C_TO_STRING_PLAIN));
        } else if(!strcmp(c->op, "context") && robject) {
          free(p->last_context);
          p->last_context = xstrdup(json_object_to_json_string_ext(result, JSON_C_TO_STRING_PLAIN));
        } else if(!strcmp(c->op, "state") && robject) {
          json_object *st = G(result, "status");
          json_object *cx = G(result, "context");
          if(st && json_object_get_type(st) == json_type_object) {
            free(p->last_status);
            p->last_status = xstrdup(json_object_to_json_string_ext(st, JSON_C_TO_STRING_PLAIN));
          }
          if(cx && json_object_get_type(cx) == json_type_object) {
            free(p->last_context);
            p->last_context = xstrdup(json_object_to_json_string_ext(cx, JSON_C_TO_STRING_PLAIN));
          }
          /* The snapshot reflects every event up to here, so a client that
             applies it and then streams from this seq misses nothing. */
          A(result, "seq", json_object_new_int64(p->seq));
          A(result, "busy", B(0));
          A(result, "queued", pane_queued_json(p));
        } else if(!strcmp(c->op, "clear") || !strcmp(c->op, "new") ||
                  !strcmp(c->op, "resume") || !strcmp(c->op, "fork")) {
          free(p->last_status); p->last_status = 0;
          free(p->last_context); p->last_context = 0;
        }
      }
      if(robject) rj = json_object_to_json_string_ext(result, JSON_C_TO_STRING_PLAIN);
      if(c->waiter) {
        if(ok && result) {
          conn_json(c->waiter, 200, rj ? rj : "{}");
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
  /* Track the reply currently streaming so a page reload mid-turn can
     show progress before the engine saves the assistant message. */
  /* Nested subagent events carry "sub": they stay out of the pane's own
     turn state and only stream to the browser. */
  const char *evtype = GS(o, "type");
  if(evtype && !GS(o, "sub")) {
    if(!strcmp(evtype, "request") || !strcmp(evtype, "tool_start") ||
       !strcmp(evtype, "turn_end")) {
      p->live_text.n = 0;
      p->live_reason.n = 0;
      if(p->live_text.p) p->live_text.p[0] = 0;
      if(p->live_reason.p) p->live_reason.p[0] = 0;
    } else if(!strcmp(evtype, "text") || !strcmp(evtype, "text_delta")) {
      const char *t = GS(o, "text");
      if(t) bs(&p->live_text, t);
    } else if(!strcmp(evtype, "reasoning")) {
      const char *t = GS(o, "text");
      if(t) bs(&p->live_reason, t);
    }
  }
  /* Engine events get a sequence number, enter the replay ring and stream to
     pane subscribers. */
  pane_broadcast_event(p, line);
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
  /* Also reached after pane_died(): the worker may still be running a tool. */
  if(p->pid > 0) kill(-p->pid, SIGTERM);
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
  bfree(&p->live_text);
  bfree(&p->live_reason);
  for(size_t i = 0; i < p->ev_len; i++)
    free(p->ev[(p->ev_head + i) % p->ev_cap].line);
  free(p->ev);
  free(p->last_status);
  free(p->last_context);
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

static json_object *parse_body(const char *body, size_t len);

/* POST /api/fs/mkdir {"path": dir, "name": folder} */
static void handle_fs_mkdir(CONN *c, const char *body, size_t len) {
  json_object *req = parse_body(body, len);
  const char *path = GS(req, "path");
  const char *name = GS(req, "name");
  if(!path || !*path || !name || !*name) {
    conn_error(c, 400, "bad request");
    json_object_put(req);
    return;
  }
  size_t nl = strlen(name);
  int plain = nl < 256 && strcmp(name, ".") && strcmp(name, "..") &&
              name[0] != ' ' && name[nl - 1] != ' ';
  for(size_t i = 0; plain && i < nl; i++) {
    unsigned char ch = (unsigned char)name[i];
    if(ch == '/' || ch < 0x20) plain = 0;
  }
  if(!plain) {
    conn_error(c, 400, "bad folder name");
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
  char *full = join_path(resolved, name);
  if(strlen(full) >= PATH_MAX) {
    free(full);
    conn_error(c, 400, "path too long");
    json_object_put(req);
    return;
  }
  if(mkdir(full, 0755) != 0) {
    int e = errno;
    free(full);
    conn_error(c, e == EEXIST ? 409 : 400,
               e == EEXIST ? "already exists" : strerror(e));
    json_object_put(req);
    return;
  }
  json_object *out = json_object_new_object();
  A(out, "path", S(full));
  const char *j = json_object_to_json_string_ext(out, JSON_C_TO_STRING_PLAIN);
  conn_json(c, 200, j);
  json_object_put(out);
  free(full);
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
    A(row, "session_id", S(p->session_id));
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

/* Snapshot the pinned session from disk while its worker is busy running a
   turn; the worker cannot answer ops until soloua_send() returns. */
static json_object *pane_transcript_snapshot(PANE *p) {
  json_object *out = json_object_new_object();
  json_object *arr = json_object_new_array();
  A(out, "messages", arr);
  json_object *ssn = 0;
  if(p && p->session_id[0]) {
    char *dir = join_path(p->workspace, ".soloua_sessions");
    BUF fp; bg(&fp);
    bf(&fp, "%s/%s.json", dir, p->session_id);
    free(dir);
    size_t len = 0;
    char *raw = read_file(fp.p, &len);
    bfree(&fp);
    if(raw) {
      ssn = json_tokener_parse(raw);
      free(raw);
    }
  }
  const char *last_role = 0;
  json_object *ms = ssn && json_object_get_type(ssn) == json_type_object ? G(ssn, "messages") : 0;
  if(ms && json_object_get_type(ms) == json_type_array) {
    for(size_t i = 0; i < json_object_array_length(ms); i++) {
      json_object *m = json_object_array_get_idx(ms, (int)i);
      if(!m || json_object_get_type(m) != json_type_object) continue;
      const char *role = GS(m, "role");
      if(!role || !strcmp(role, "system")) continue;
      json_object *o = json_object_new_object();
      A(o, "role", S(role));
      const char *s = GS(m, "content");
      if(s) A(o, "content", S(s));
      s = GS(m, "reasoning");
      if(!s) s = GS(m, "reasoning_content");
      if(s) A(o, "reasoning", S(s));
      s = GS(m, "tool_call_id");
      if(s) A(o, "tool_call_id", S(s));
      json_object *tc = G(m, "tool_calls");
      if(tc && json_object_get_type(tc) == json_type_array) A(o, "tool_calls", json_object_get(tc));
      json_object *imgs = G(m, "images");
      if(imgs && json_object_get_type(imgs) == json_type_array)
        A(o, "images", N((int)json_object_array_length(imgs)));
      json_object_array_add(arr, o);
      last_role = role;
    }
  }
  const char *live = "request";
  int last_assistant = last_role && !strcmp(last_role, "assistant");
  if(p && !last_assistant && (p->live_text.n || p->live_reason.n)) {
    json_object *o = json_object_new_object();
    A(o, "role", S("assistant"));
    if(p->live_text.n) A(o, "content", S(p->live_text.p ? p->live_text.p : ""));
    if(p->live_reason.n) A(o, "reasoning", S(p->live_reason.p ? p->live_reason.p : ""));
    A(o, "live", B(1));
    json_object_array_add(arr, o);
    live = "text";
  } else if(last_assistant) {
    live = "tool";
  }
  A(out, "live", S(live));
  if(ssn && json_object_get_type(ssn) == json_type_object) {
    json_object *co = G(ssn, "compaction");
    if(co && json_object_get_type(co) == json_type_object) {
      json_object *c = json_object_new_object();
      A(c, "first_kept_index", N(GN(co, "first_kept_index", 0)));
      A(c, "tokens_before", N(GN(co, "tokens_before", 0)));
      A(out, "compaction", c);
    }
  }
  if(ssn) json_object_put(ssn);
  return out;
}

static void respond_pane_status(CONN *c, PANE *p) {
  if(p->last_status) {
    conn_json(c, 200, p->last_status);
    return;
  }
  json_object *o = json_object_new_object();
  A(o, "workspace", S(p->workspace));
  A(o, "session_id", S(p->session_id));
  const char *j = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  conn_json(c, 200, j ? j : "{}");
  json_object_put(o);
}

/* Snapshot while a turn runs: the worker cannot answer, so the pane state
   comes from the cached status/context plus the session file and live reply. */
static json_object *pane_state_snapshot(PANE *p) {
  json_object *out = json_object_new_object();
  A(out, "seq", json_object_new_int64(p->seq));
  A(out, "busy", B(pane_streaming(p) ? 1 : 0));
  json_object *st = p->last_status ? json_tokener_parse(p->last_status) : 0;
  if(!st || json_object_get_type(st) != json_type_object) {
    if(st) json_object_put(st);
    st = json_object_new_object();
    A(st, "workspace", S(p->workspace));
    A(st, "session_id", S(p->session_id));
  }
  A(out, "status", st);
  json_object *cx = p->last_context ? json_tokener_parse(p->last_context) : 0;
  if(!cx || json_object_get_type(cx) != json_type_object) {
    if(cx) json_object_put(cx);
    cx = json_object_new_object();
  }
  A(out, "context", cx);
  A(out, "transcript", pane_transcript_snapshot(p));
  A(out, "queued", pane_queued_json(p));
  return out;
}

/* One SSE stream for every pane: `?since=p1:N,p2:M` replays each pane's
   missed events (or resets that pane) and then streams all panes live. */
static void handle_global_events(CONN *c, const char *query) {
  struct { char id[16]; long long since; } cur[MAX_PANES];
  size_t ncur = 0;
  char sv[2048];
  if(query_param(query, "since", sv, sizeof sv) && *sv) {
    char *s = sv;
    for(;;) {
      char *comma = strchr(s, ',');
      if(comma) *comma = 0;
      char *colon = strchr(s, ':');
      if(colon && ncur < MAX_PANES) {
        *colon = 0;
        char *end = 0;
        long long v = strtoll(colon + 1, &end, 10);
        if(*s && strlen(s) < sizeof cur[ncur].id && end && !*end && v >= 0) {
          snprintf(cur[ncur].id, sizeof cur[ncur].id, "%s", s);
          cur[ncur].since = v;
          ncur++;
        }
      }
      if(!comma) break;
      s = comma + 1;
    }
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
  c->pane = 0; /* every pane */
  c->pinged = time(0);
  conn_append(c, "retry: 2000\n\n", strlen("retry: 2000\n\n"));
  for(size_t i = 0; i < ncur; i++) {
    PANE *p = pane_find(cur[i].id);
    if(!p || !pane_alive(p)) continue;
    long long since = cur[i].since;
    if(since >= p->seq) continue;
    if(p->ev_len && since + 1 >= p->ev_oldest) {
      for(size_t j = 0; j < p->ev_len; j++) {
        EVLOG *e = &p->ev[(p->ev_head + j) % p->ev_cap];
        if(e->seq > since) conn_send_mux_event(c, p->id, e->seq, e->line);
      }
    } else {
      char reset[128];
      snprintf(reset, sizeof reset,
               "data: {\"type\":\"reset\",\"pane\":\"%s\"}\n\n", p->id);
      conn_append(c, reset, strlen(reset));
    }
  }
}

/* Length-checked compare for the access token, without early exit. */
static int token_eq(const char *a, const char *b) {
  if(!a || !b) return 0;
  size_t la = strlen(a), lb = strlen(b);
  if(la != lb) return 0;
  unsigned char diff = 0;
  for(size_t i = 0; i < la; i++) diff |= (unsigned char)(a[i] ^ b[i]);
  return diff == 0;
}

static void handle_pane_action(CONN *c, const char *method, const char *id, const char *action,
                               const char *body, size_t len, const char *query,
                               const char *last_event_id) {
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
      long long since = -1;
      if(last_event_id && *last_event_id) {
        char *end = 0;
        long long v = strtoll(last_event_id, &end, 10);
        if(end && !*end && v >= 0) since = v;
      }
      char sv[32];
      if(since < 0 && query_param(query, "since", sv, sizeof sv) && *sv) {
        char *end = 0;
        long long v = strtoll(sv, &end, 10);
        if(end && !*end && v >= 0) since = v;
      }
      if(since < 0) since = p->seq; /* no cursor given: stream live events only */
      const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "Transfer-Encoding: chunked\r\n"
        "X-Accel-Buffering: no\r\n\r\n";
      conn_append(c, hdr, strlen(hdr));
      c->sse = 1;
      c->pinged = time(0);
      conn_append(c, "retry: 2000\n\n", strlen("retry: 2000\n\n"));
      if(since < p->seq) {
        if(p->ev_len && since + 1 >= p->ev_oldest) {
          c->pane = p;
          for(size_t i = 0; i < p->ev_len; i++) {
            EVLOG *e = &p->ev[(p->ev_head + i) % p->ev_cap];
            if(e->seq > since) conn_send_event(c, e->seq, e->line);
          }
        } else {
          /* The ring no longer covers the gap: ask the client for a snapshot. */
          const char *reset = "data: {\"type\":\"reset\"}\n\n";
          conn_append(c, reset, strlen(reset));
          c->close_after = 1;
        }
      } else c->pane = p;
      return;
    }
    conn_error(c, 405, "method not allowed");
    return;
  }
  if(!strcmp(action, "state")) {
    if(strcmp(method, "GET") != 0) {
      conn_error(c, 405, "method not allowed");
      return;
    }
    if(!pane_alive(p)) {
      conn_error(c, 410, "pane exited");
      return;
    }
    if(pane_streaming(p)) {
      json_object *snap = pane_state_snapshot(p);
      const char *j = json_object_to_json_string_ext(snap, JSON_C_TO_STRING_PLAIN);
      conn_json(c, 200, j ? j : "{}");
      json_object_put(snap);
      return;
    }
    json_object *cmd = json_object_new_object();
    A(cmd, "cmd", S("op"));
    A(cmd, "op", S("state"));
    pane_enqueue(p, c, cmd);
    return;
  }
  if(!is_post) {
    conn_error(c, 405, "method not allowed");
    return;
  }
  if(!strcmp(action, "cancel")) {
    if(pane_alive(p) && p->busy && p->cur && p->cur->send) kill(p->pid, SIGUSR1);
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
    json_object *imgs = G(req, "images");
    if(imgs && json_object_get_type(imgs) == json_type_array &&
       json_object_array_length(imgs) > 0)
      A(cmd, "images", json_object_get(imgs));
    json_object_put(req);
    /* Answer right away: a turn can run for minutes and reverse proxies time
       out waiting for response headers. The outcome streams as turn_end.
       A send arriving while the pane is busy waits in the pane queue; pending
       says how many sends are waiting, including this one. */
    pane_enqueue(p, 0, cmd);
    char okline[64];
    snprintf(okline, sizeof okline, "{\"queued\":true,\"pending\":%d}", pane_send_count(p));
    conn_json(c, 200, okline);
    return;
  }
  if(!strcmp(action, "unqueue")) {
    json_object *req = parse_body(body, len);
    int idx = GN(req, "index", -1);
    json_object_put(req);
    int seen = -1, removed = 0;
    CMD **pp = &p->head;
    while(*pp) {
      CMD *k = *pp;
      if(k->send && ++seen == idx) {
        *pp = k->next;
        if(p->tail == k) p->tail = 0;
        cmd_free(k);
        removed = 1;
        break;
      }
      pp = &k->next;
    }
    if(!removed) {
      conn_error(c, 404, "no such queued message");
      return;
    }
    if(!p->head) p->tail = 0;
    else if(!p->tail) {
      for(CMD *k = p->head; k; k = k->next) p->tail = k;
    }
    json_object *out = json_object_new_object();
    A(out, "ok", B(1));
    A(out, "queued", pane_queued_json(p));
    const char *oj = json_object_to_json_string_ext(out, JSON_C_TO_STRING_PLAIN);
    conn_json(c, 200, oj ? oj : "{}");
    json_object_put(out);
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
    /* Page reloads during a turn need the transcript, status and context
       immediately; the worker is blocked in soloua_send() meanwhile. The
       session picker needs the session list too, so read it from disk. */
    if(p->busy && p->cur && p->cur->send) {
      if(!strcmp(op, "status")) {
        respond_pane_status(c, p);
        json_object_put(req);
        return;
      }
      if(!strcmp(op, "transcript")) {
        json_object *tr = pane_transcript_snapshot(p);
        const char *j = json_object_to_json_string_ext(tr, JSON_C_TO_STRING_PLAIN);
        conn_json(c, 200, j ? j : "{}");
        json_object_put(tr);
        json_object_put(req);
        return;
      }
      if(!strcmp(op, "context")) {
        conn_json(c, 200, p->last_context ? p->last_context : "{}");
        json_object_put(req);
        return;
      }
      if(!strcmp(op, "resume")) {
        const char *rid = GS(G(req, "args"), "id");
        if(!rid || !*rid) {
          char *j = soloua_sessions(p->workspace);
          conn_json(c, 200, j ? j : "{}");
          soloua_free(j);
          json_object_put(req);
          return;
        }
      }
    }
    json_object *cmd = json_object_new_object();
    A(cmd, "cmd", S("op"));
    A(cmd, "op", S(op));
    json_object *args = G(req, "args");
    if(args && json_object_get_type(args) == json_type_object)
      A(cmd, "args", json_object_get(args));
    if(!strcmp(op, "clear") || !strcmp(op, "new")) p->session_id[0] = 0;
    json_object_put(req);
    pane_enqueue(p, c, cmd);
    return;
  }
  conn_error(c, 404, "unknown pane action");
}

static void dispatch(CONN *c, const char *method, const char *target,
                     const char *body, size_t len, const char *host,
                     const char *origin, const char *htoken, const char *lseid) {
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
  int authed = token_eq(htoken, TOKEN);
  if(!authed && query[0]) {
    char qt[128];
    if(query_param(query, "token", qt, sizeof qt) && token_eq(qt, TOKEN)) authed = 1;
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
  if(!strcmp(path, "/api/fs/mkdir")) {
    if(!is_post) {
      conn_error(c, 405, "method not allowed");
      return;
    }
    handle_fs_mkdir(c, body, len);
    return;
  }
  if(!strcmp(path, "/api/events")) {
    if(!is_get) {
      conn_error(c, 405, "method not allowed");
      return;
    }
    handle_global_events(c, query);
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
    handle_pane_action(c, method, id, slash + 1, body, len, query, lseid);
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
  char host[256] = "", origin[256] = "", htoken[256] = "", lseid[64] = "";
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
    else if(hl > 14 && !strncasecmp(p, "last-event-id:", 14)) { v = p + 14; vlen = hl - 14; snprintf(lseid, sizeof lseid, "%.*s", (int)vlen, v); }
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
  const char *vals[] = { host, origin, htoken, lseid };
  for(int i = 0; i < 4; i++) {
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
  dispatch(c, method, target, body, clen, host, origin, htoken, lseid);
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
      /* A real event, not a comment: the browser ignores comments, and the
         client needs visible traffic to detect a half-open dead connection. */
      const char *ping = "data: {\"type\":\"ping\"}\n\n";
      conn_append(c, ping, strlen(ping));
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
          if(!conn_new(fd)) {
            close(fd);
            break;
          }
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
    for(;;) {
      int st;
      pid_t w = waitpid_nointr(-1, &st, WNOHANG);
      if(w <= 0) break;
      for(PANE *p = PANES; p; p = p->next)
        if(p->pid == w) p->pid = 0; /* reaped: never signal this pid again */
    }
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
  if(token_arg && *token_arg) {
    /* The token travels in a header and a query string, and the broker matches
       it from fixed-size buffers: keep it short and printable. */
    size_t tn = strlen(token_arg);
    int bad = tn > 100;
    for(const char *t = token_arg; !bad && *t; t++)
      if((unsigned char)*t <= 0x20 || (unsigned char)*t >= 0x7f) bad = 1;
    if(bad) {
      fprintf(stderr, "soloua-web: --token must be 1-100 printable characters without spaces\n");
      return 2;
    }
  }
  TOKEN = token_arg && *token_arg ? xstrdup(token_arg) : random_token();
  if(!TOKEN) return 2;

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
  while(waitpid_nointr(-1, &st, 0) > 0) {}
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
