/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: events, shared helpers, context plumbing and the public lifecycle.
  Front ends use libsoloua.h; engine modules share internals via engine.h.
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <errno.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>

soloua_ctx *SOLOUA_CUR = 0;

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */

void setstr(char **slot, const char *v) { free(*slot); *slot = xstrdup(v); }

void oneline(char *dst, size_t n, const char *s, size_t max) {
  size_t i = 0;
  if(!n) return;
  if(max >= n) max = n - 1;
  for(; s && s[i] && i < max; i++) {
    unsigned char c = (unsigned char)s[i];
    dst[i] = (c < 0x20 || c == 0x7f) ? ' ' : s[i];
  }
  dst[i] = 0;
}

int parse_bool_value(const char *s, int *out) {
  if(!strcasecmp(s, "true") || !strcasecmp(s, "yes") || !strcasecmp(s, "on") || !strcmp(s, "1")) {
    *out = 1;
    return 1;
  }
  if(!strcasecmp(s, "false") || !strcasecmp(s, "no") || !strcasecmp(s, "off") || !strcmp(s, "0")) {
    *out = 0;
    return 1;
  }
  return 0;
}

int parse_double_value(const char *s, double *out) {
  if(!s || !*s) return 0;
  char *end = 0;
  errno = 0;
  double d = strtod(s, &end);
  if(end == s || errno || !isfinite(d)) return 0;
  while(*end == ' ' || *end == '\t') end++;
  if(*end) return 0;
  *out = d;
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Events                                                                    */

json_object *ev_new(const char *type) {
  json_object *o = json_object_new_object();
  A(o, "type", S(type));
  return o;
}

void eng_emit(json_object *ev) {
  soloua_ctx *c = SOLOUA_CUR;
  if(!ev) return;
  if(c && c->on_event) {
    const char *s = json_object_to_json_string_ext(ev, JSON_C_TO_STRING_PLAIN);
    if(s) c->on_event(c->ud, s);
  }
  json_object_put(ev);
}

void emit_type(const char *type) { eng_emit(ev_new(type)); }

void emit_text(const char *type, const char *text) {
  json_object *o = ev_new(type);
  A(o, "text", S(text ? text : ""));
  eng_emit(o);
}

void eng_event_compacted(long before, long after, size_t boundary) {
  json_object *o = ev_new("context_compacted");
  A(o, "before", json_object_new_int64(before));
  A(o, "after", json_object_new_int64(after));
  A(o, "kept_from", json_object_new_int64((long long)boundary));
  eng_emit(o);
}

void provider_error_msg(const char *method, const char *path, const char *msg, const char *body) {
  char snip[300];
  oneline(snip, sizeof snip, body ? body : "", 260);
  json_object *o = ev_new("provider_error");
  A(o, "method", S(method ? method : ""));
  A(o, "path", S(path ? path : ""));
  A(o, "endpoint", S(EP ? EP : ""));
  A(o, "message", S(msg ? msg : "request failed"));
  A(o, "body", S(snip));
  eng_emit(o);
}

/* ------------------------------------------------------------------------- */
/* Lifecycle                                                                 */

static void init_runtime_config(void) {
  load_defaults();
  load_config_file();
  load_env_overrides();
  if(EP) strip_trailing_slashes(EP);
  if(!TMP) {
    const char *e = getenv("TMPDIR");
    e = e ? e : "/tmp";
    BUF tb; bg(&tb);
    bf(&tb, "%s/soloua", e);
    SOLOUA_CUR->tmp = tb.p;
  }
  if(!SH[0]) {
    const char *e = getenv("SHELL");
    if(!access("/bin/bash", X_OK)) snprintf(SH, sizeof SH, "/bin/bash");
    else if(e && *e && !access(e, X_OK) && strlen(e) < sizeof SH) snprintf(SH, sizeof SH, "%s", e);
    else snprintf(SH, sizeof SH, "/bin/sh");
  }
}

soloua_ctx *soloua_open(const soloua_options *opt, char **err) {
  if(err) *err = 0;
  if(!opt || opt->size < sizeof(soloua_options)) {
    if(err) *err = xstrdup("soloua_options size mismatch");
    return 0;
  }
  soloua_ctx *ctx = calloc(1, sizeof *ctx);
  if(!ctx) {
    if(err) *err = xstrdup("out of memory");
    return 0;
  }
  SOLOUA_CUR = ctx;
  if(opt) {
    if(opt->config_file && *opt->config_file) ctx->cfg_file_arg = xstrdup(opt->config_file);
    ctx->ud = opt->ud;
    ctx->on_event = opt->on_event;
  }
  config_dir_set_explicit(ctx->cfg_file_arg);
  if(opt && opt->workspace && *opt->workspace) ctx->workspace = xstrdup(opt->workspace);
  else {
    char cwd[4096];
    if(getcwd(cwd, sizeof cwd)) ctx->workspace = xstrdup(cwd);
    else ctx->workspace = xstrdup(".");
  }
  init_runtime_config();
  /* Session paths live in the workspace. */
  {
    size_t n = strlen(ctx->workspace) + 32;
    ctx->sf = malloc(n);
    if(!ctx->sf) {
      if(err) *err = xstrdup("out of memory");
      soloua_close(ctx);
      return 0;
    }
    snprintf(ctx->sf, n, "%s/.soloua_sess.json", ctx->workspace);
    ctx->sdir = path_join(ctx->workspace, ".soloua_sessions");
  }
  return ctx;
}

/* Config/env values set explicitly at startup win over saved session values. */
typedef struct {
  char *model, *reason;
  int has_temp;
  double temp;
  unsigned char model_src, reason_src, temp_src;
} START_OVERRIDES;

static void overrides_capture(START_OVERRIDES *ov) {
  ov->model = CFG_SET_MODEL ? xstrdup(MOD) : 0;
  ov->reason = CFG_SET_REASON ? xstrdup(RSN) : 0;
  ov->has_temp = CFG_SET_TEMP;
  ov->temp = TEMP;
  ov->model_src = CFG_SRC[CK_MODEL];
  ov->reason_src = CFG_SRC[CK_REASONING];
  ov->temp_src = CFG_SRC[CK_TEMPERATURE];
}

static void overrides_apply(START_OVERRIDES *ov) {
  if(ov->model) {
    setstr(&MOD, ov->model);
    A(SSN, "model", S(ov->model));
    CFG_SRC[CK_MODEL] = ov->model_src;
    free(ov->model);
    ov->model = 0;
  }
  if(ov->has_temp) {
    TEMP = ov->temp;
    A(SSN, "temperature", D(TEMP));
    CFG_SRC[CK_TEMPERATURE] = ov->temp_src;
  }
  if(ov->reason) {
    setstr(&RSN, ov->reason);
    A(SSN, "reasoning_effort", S(ov->reason));
    CFG_SRC[CK_REASONING] = ov->reason_src;
    free(ov->reason);
    ov->reason = 0;
  }
}

static void overrides_free(START_OVERRIDES *ov) {
  free(ov->model);
  free(ov->reason);
}

static int start_session(int resume_flag) {
  START_OVERRIDES ov;
  overrides_capture(&ov);
  if(resume_flag) {
    session_load();
    if(!SSN) {
      overrides_free(&ov);
      return 2;
    }
  } else {
    /* Never auto-resume: keep any previous current session for /resume, then start fresh. */
    session_load();
    if(SSN) session_save();
    create_session();
  }
  ensure_session_id(0);
  if(resume_flag) sync_globals_from_session();
  /* Config/env overrides saved settings when explicitly present at startup. */
  overrides_apply(&ov);
  sync_session_defaults();
  overrides_free(&ov);
  return 0;
}

/* Registries shared by soloua_start() and soloua_attach(). */
static void start_registries(soloua_ctx *ctx) {
  SOLOUA_CUR = ctx;
  struct stat st;
  const char *tmp = ctx->tmp;
  if(tmp && stat(tmp, &st)) mkdir_p(tmp);
  load_user_commands();
  load_skills();
  mcp_init();
  plugin_init();
}

int soloua_start(soloua_ctx *ctx, int resume) {
  if(!ctx) return 1;
  SOLOUA_CUR = ctx;
  if(resume && (!SF || !path_exists(SF))) return 1;
  start_registries(ctx);
  return start_session(resume);
}

int soloua_attach(soloua_ctx *ctx, const char *session_id) {
  if(!ctx) return 1;
  SOLOUA_CUR = ctx;
  start_registries(ctx);
  START_OVERRIDES ov;
  overrides_capture(&ov);
  int rc = session_attach(session_id);
  if(rc != 0) {
    overrides_free(&ov);
    return rc;
  }
  ensure_session_id(0);
  if(session_id && *session_id) sync_globals_from_session();
  overrides_apply(&ov);
  sync_session_defaults();
  overrides_free(&ov);
  return 0;
}

#define SEND_MAX_IMAGES 8

int soloua_send_images(soloua_ctx *ctx, const char *text, const char *images_json) {
  if(!ctx) return 1;
  SOLOUA_CUR = ctx;
  ctx->in = 0;
  json_object *imgs = 0;
  if(images_json && *images_json) {
    json_object *parsed = json_tokener_parse(images_json);
    if(parsed && json_object_get_type(parsed) == json_type_array) {
      imgs = json_object_new_array();
      size_t n = json_object_array_length(parsed);
      for(size_t i = 0; i < n && i < SEND_MAX_IMAGES; i++) {
        json_object *im = json_object_array_get_idx(parsed, (int)i);
        const char *mime = GS(im, "mime_type");
        const char *data = GS(im, "data");
        if(!mime || strncmp(mime, "image/", 6) != 0 || !data || !*data) continue;
        json_object *o = json_object_new_object();
        A(o, "mime_type", S(mime));
        A(o, "data", S(data));
        json_object_array_add(imgs, o);
      }
      if(!json_object_array_length(imgs)) {
        json_object_put(imgs);
        imgs = 0;
      }
    }
    if(parsed) json_object_put(parsed);
  }
  int rc = ask(text ? text : "", imgs);
  if(imgs) json_object_put(imgs);
  return rc;
}

int soloua_send(soloua_ctx *ctx, const char *text) {
  return soloua_send_images(ctx, text, 0);
}

void soloua_cancel(soloua_ctx *ctx) {
  if(ctx) ctx->in = 1;
}

void soloua_close(soloua_ctx *ctx) {
  if(!ctx) return;
  SOLOUA_CUR = ctx;
  plugin_shutdown();
  mcp_shutdown();
  tool_custom_unload();
  free_user_commands();
  free_skills();
  free_models();
  free(EP); free(KEY); free(MOD); free(RSN); free(SYS); free(SF); free(SDIR);
  free(TMP); free(UA); free(SESS_HDR); free(CFG_FILE); free(CFG_FILE_ARG);
  free(ctx->workspace);
  if(ctx->ssn) json_object_put(ctx->ssn);
  if(SOLOUA_CUR == ctx) SOLOUA_CUR = 0;
  free(ctx);
}

void soloua_free(void *p) { free(p); }

int soloua_plugin_worker(int argc, char **argv) { return plugin_worker_main(argc, argv); }
