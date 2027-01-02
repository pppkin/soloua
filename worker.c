/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  soloua-web engine worker: one pane is one process owning one engine context
  and one pinned session. Commands arrive as JSON lines on stdin, events and
  replies leave as JSON lines on stdout:
    -> {"id":1,"cmd":"send","text":"..."}     <- {"res":1,"ok":true,"result":{"rc":0}}
    -> {"id":2,"cmd":"op","op":"status","args":{...}}  <- {"res":2,"ok":true,"result":{...}}
    -> {"id":3,"cmd":"shutdown"}
  Engine events are written as bare JSON objects (they never carry "res").
  SIGUSR1 asks the running turn to stop (soloua_cancel).
*/
#define _POSIX_C_SOURCE 200809L

#include "libsoloua.h"
#include "util.h"
#include "web.h"
#include <errno.h>
#include <signal.h>
#include <unistd.h>

static soloua_ctx *WCTX;
static volatile sig_atomic_t WQUIT;

static void on_cancel(int sig) {
  (void)sig;
  if(WCTX) soloua_cancel(WCTX);
}

/* Broker shutdown: stop the running turn (its tools kill their own child
   process groups) so the main loop can exit and soloua_close can stop MCP
   servers and plugin workers. */
static void on_term(int sig) {
  (void)sig;
  WQUIT = 1;
  if(WCTX) soloua_cancel(WCTX);
}

static void write_all_fd(int fd, const char *p, size_t n) {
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

static void write_line(const char *s) {
  write_all_fd(1, s, strlen(s));
  write_all_fd(1, "\n", 1);
}

/* Events are already JSON objects; forward them verbatim. */
static void worker_event(void *ud, const char *ev) {
  (void)ud;
  if(ev && *ev) write_line(ev);
}

static void reply(int id, int ok, const char *result_json) {
  BUF b; bg(&b);
  bf(&b, "{\"res\":%d,\"ok\":%s", id, ok ? "true" : "false");
  if(result_json && *result_json) {
    bs(&b, ",\"result\":");
    bs(&b, result_json);
  }
  bs(&b, "}");
  write_line(b.p);
  bfree(&b);
}

static void reply_error(int id, const char *msg) {
  json_object *o = json_object_new_object();
  A(o, "error", S(msg ? msg : "error"));
  const char *j = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  reply(id, 0, j);
  json_object_put(o);
}

static void ready_line(int ok, const char *msg) {
  json_object *o = json_object_new_object();
  A(o, "ready", B(ok));
  if(!ok) A(o, "error", S(msg ? msg : "engine failed"));
  write_line(json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN));
  json_object_put(o);
}

/* argv: <exe> --engine-worker <workspace> <session_id or ""> <config or ""> */
int web_worker_main(int argc, char **argv) {
  const char *ws = argc > 2 ? argv[2] : 0;
  const char *sid = argc > 3 ? argv[3] : "";
  const char *cfg = argc > 4 ? argv[4] : "";
  if(!ws || !*ws) {
    fprintf(stderr, "soloua-web: --engine-worker needs a workspace\n");
    return 2;
  }
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_cancel;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART; /* an idle cancel must not break the read loop */
  sigaction(SIGUSR1, &sa, 0);
  sa.sa_handler = on_term;
  sa.sa_flags = 0; /* let getline return EINTR so the loop sees WQUIT */
  sigaction(SIGTERM, &sa, 0);
  sigaction(SIGINT, &sa, 0);
  /* Tools and shell commands work in the process cwd. */
  if(chdir(ws) != 0) {
    BUF b; bg(&b);
    bf(&b, "cannot enter workspace: %s", strerror(errno));
    ready_line(0, b.p);
    bfree(&b);
    return 1;
  }
  soloua_options opt;
  memset(&opt, 0, sizeof opt);
  opt.size = sizeof opt;
  opt.workspace = ws;
  opt.config_file = (cfg && *cfg) ? cfg : 0;
  opt.on_event = worker_event;
  char *err = 0;
  WCTX = soloua_open(&opt, &err);
  if(!WCTX) {
    ready_line(0, err ? err : "cannot open engine");
    soloua_free(err);
    return 1;
  }
  int rc = soloua_attach(WCTX, (sid && *sid) ? sid : 0);
  if(rc != 0) {
    ready_line(0, rc == 1 ? "session not found" : "session cannot be loaded");
    soloua_close(WCTX);
    return 1;
  }
  ready_line(1, 0);

  char *line = 0;
  size_t cap = 0;
  ssize_t n;
  while(!WQUIT) {
    errno = 0;
    n = getline(&line, &cap, stdin);
    if(n <= 0) {
      if(WQUIT) break;
      if(errno == EINTR) { clearerr(stdin); continue; }
      break;
    }
    if(line[n - 1] == '\n') line[n - 1] = 0;
    if(!*line) continue;
    json_object *o = json_tokener_parse(line);
    if(!o || json_object_get_type(o) != json_type_object) {
      if(o) json_object_put(o);
      reply_error(0, "invalid command");
      continue;
    }
    int id = GN(o, "id", 0);
    const char *cmd = GS(o, "cmd");
    if(cmd && !strcmp(cmd, "send")) {
      const char *text = GS(o, "text");
      json_object *imgs = G(o, "images");
      int src;
      if(imgs && json_object_get_type(imgs) == json_type_array) {
        const char *aj = json_object_to_json_string_ext(imgs, JSON_C_TO_STRING_PLAIN);
        src = soloua_send_images(WCTX, text ? text : "", aj);
      } else src = soloua_send(WCTX, text ? text : "");
      BUF r; bg(&r);
      bf(&r, "{\"rc\":%d}", src);
      reply(id, 1, r.p);
      bfree(&r);
    } else if(cmd && !strcmp(cmd, "op")) {
      const char *op = GS(o, "op");
      json_object *args = G(o, "args");
      char *result = 0;
      if(op && *op) {
        if(args && json_object_get_type(args) == json_type_object) {
          const char *aj = json_object_to_json_string_ext(args, JSON_C_TO_STRING_PLAIN);
          result = soloua_op(WCTX, op, aj);
        } else result = soloua_op(WCTX, op, 0);
      }
      if(result) {
        reply(id, 1, result);
        soloua_free(result);
      } else reply_error(id, "op failed");
    } else if(cmd && !strcmp(cmd, "shutdown")) {
      reply(id, 1, "{\"ok\":true}");
      json_object_put(o);
      break;
    } else reply_error(id, "unknown command");
    json_object_put(o);
  }
  free(line);
  soloua_ctx *ctx = WCTX;
  WCTX = 0; /* a signal during close must not reach a freed context */
  soloua_close(ctx);
  return 0;
}
