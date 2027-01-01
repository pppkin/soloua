/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: public library interface (libsoloua).
  A front end opens a context, sends user turns with soloua_send() and calls
  soloua_op() for everything else. The engine reports progress as JSON event
  strings through the sink, returns operation results as JSON strings, never
  writes to stdout and never installs signal handlers.
*/
#ifndef LIBSOLOUA_H
#define LIBSOLOUA_H

#define SOLOUA_VERSION "0.1.1"
/* Bumped only when the ABI breaks; the shared library's SONAME major tracks it. */
#define SOLOUA_ABI_VERSION 1

#if defined(__GNUC__) || defined(__clang__)
#define SOLOUA_API __attribute__((visibility("default")))
#else
#define SOLOUA_API
#endif

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct soloua_ctx soloua_ctx;

/* Event sink: ev is a JSON object string valid only during the call. */
typedef void (*soloua_event_fn)(void *ud, const char *ev);

/* Start with soloua_options o = { sizeof o, ... } so newer engines can
   extend the struct without breaking older front ends. */
typedef struct {
  size_t size;             /* sizeof(soloua_options) */
  const char *config_file; /* -c/--config file, NULL for the default lookup */
  const char *workspace;   /* session and prompt workspace, NULL for cwd */
  void *ud;
  soloua_event_fn on_event;
} soloua_options;

/* Loads configuration and resolves paths. No sessions, registries, plugins
   or MCP servers are started yet, so config-only front ends can query. */
SOLOUA_API soloua_ctx *soloua_open(const soloua_options *opt, char **err);

/* Loads skills, custom commands, MCP and plugins, then starts a fresh
   session (resume=0) or resumes the current session file (resume=1).
   Returns 0 on success, 1 when the session file is missing, 2 when it
   cannot be resumed. */
SOLOUA_API int soloua_start(soloua_ctx *ctx, int resume);

/* Loads the same registries as soloua_start() and attaches the workspace
   session .soloua_sessions/<session_id>.json. An empty or NULL session_id
   starts a fresh session. The context stays pinned: saves go only to
   .soloua_sessions/<id>.json and the current-session pointer
   (.soloua_sess.json) is never read or written, so several processes can
   drive sessions of one workspace in parallel. Tools and shell commands run
   in the process working directory; chdir() to the workspace before calling
   this if the two differ. Returns 0 on success, 1 when the session file is
   missing, 2 when it cannot be loaded. */
SOLOUA_API int soloua_attach(soloua_ctx *ctx, const char *session_id);

SOLOUA_API void soloua_close(soloua_ctx *ctx);

/* Runs one full user turn synchronously. Returns 0 ok, 1 error, 130
   interrupted. Events are emitted on the calling thread. */
SOLOUA_API int soloua_send(soloua_ctx *ctx, const char *text);

/* Same as soloua_send(), with images attached to the user message.
   images_json is a JSON array of {"mime_type":"image/...","data":"<base64>"}
   or NULL; malformed entries are ignored, at most 8 are kept. */
SOLOUA_API int soloua_send_images(soloua_ctx *ctx, const char *text, const char *images_json);

/* Asks the running turn to stop. Safe from a signal handler or another
   thread; other calls must be made from the thread that owns the context. */
SOLOUA_API void soloua_cancel(soloua_ctx *ctx);

/* Runs one operation. args_json is a JSON object string or NULL. Returns a
   malloc'd JSON object string; free with soloua_free(). Never prints. */
SOLOUA_API char *soloua_op(soloua_ctx *ctx, const char *op, const char *args_json);

/* Lists the conversation sessions stored under <workspace>/.soloua_sessions
   as {"sessions":[...]}, the same rows as soloua_op(ctx, "resume", NULL).
   Needs no context, so a front end can list sessions while its engine is
   busy with a turn. Returns a malloc'd JSON string; free with soloua_free().
   Never prints. */
SOLOUA_API char *soloua_sessions(const char *workspace);
SOLOUA_API void soloua_free(void *p);

/* Plugin hooks run in a worker process spawned by re-executing the front
   end as `argv[0] --plugin-worker ...`. Call this first in main(). */
SOLOUA_API int soloua_plugin_worker(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif
