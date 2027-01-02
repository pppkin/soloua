/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  bark-notify for Soloua.

  Sends a Bark push notification when a main-agent turn ends, so you know the
  agent is waiting for your next input. Subagent turn_end hooks are ignored. Ported from the pi extension of the same name,
  reduced to the turn_end hook (Soloua has no ask_question tool).

  Build:
    cc -shared -fPIC -I../.. $(pkg-config --cflags json-c) \
       -o bark-notify.so bark-notify.c $(pkg-config --libs json-c) -lcurl

  On macOS use -dynamiclib instead of -shared.

  Config lookup:
    1. $SOLOUA_BARK_CONFIG
    2. <config dir>/bark-notify.json (default ~/.config/soloua/)

  Supported fields: enabled, server, key, group, minRunSeconds, onSettled,
  showProject. delaySeconds/onQuestion/timeSensitive from the pi config are
  accepted but ignored: turn_end runs once and fires immediately.
*/
#include "soloua_plugin.h"
#include <curl/curl.h>
#include <json-c/json.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const soloua_plugin_desc soloua_plugin = {
  SOLOUA_PLUGIN_ABI, sizeof(soloua_plugin_desc),
  "bark-notify", "send a Bark push notification when a main-agent turn ends",
  0, 10000
};

typedef struct {
  int enabled;
  int on_settled;
  int show_project;
  char *server;
  char *key;
  char *group;
  double min_run_seconds;
} CFG;

static char *dupstr(const char *s) {
  size_t n;
  char *p;
  if(!s) s = "";
  n = strlen(s) + 1;
  p = malloc(n);
  if(p) memcpy(p, s, n);
  return p;
}

static void cfg_free(CFG *c) {
  free(c->server);
  free(c->key);
  free(c->group);
  memset(c, 0, sizeof *c);
}

static void cfg_defaults(CFG *c) {
  memset(c, 0, sizeof *c);
  c->enabled = 1;
  c->on_settled = 1;
  c->show_project = 1;
  c->server = dupstr("https://api.day.app");
  c->key = dupstr("");
  c->group = dupstr("soloua");
  c->min_run_seconds = 8.0;
}

static char *join_path(const char *a, const char *b) {
  size_t na, nb;
  char *p;
  if(!a || !*a) return dupstr(b);
  na = strlen(a);
  nb = strlen(b);
  p = malloc(na + nb + 2);
  if(!p) return 0;
  memcpy(p, a, na);
  if(p[na - 1] != '/') p[na++] = '/';
  memcpy(p + na, b, nb + 1);
  return p;
}

static char *dir_name(const char *path) {
  const char *slash = strrchr(path, '/');
  if(!slash) return dupstr(".");
  if(slash == path) return dupstr("/");
  size_t n = (size_t)(slash - path);
  char *p = malloc(n + 1);
  if(!p) return 0;
  memcpy(p, path, n);
  p[n] = 0;
  return p;
}

static char *soloua_config_dir(void) {
  const char *cfg = getenv("SOLOUA_CONFIG");
  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  if(cfg && *cfg) return dir_name(cfg);
  if(xdg && *xdg) return join_path(xdg, "soloua");
  if(home && *home) {
    char *base = join_path(home, ".config");
    char *d = base ? join_path(base, "soloua") : 0;
    free(base);
    return d;
  }
  return 0;
}

static FILE *open_existing(const char *path) {
  FILE *f;
  if(!path || !*path) return 0;
  f = fopen(path, "rb");
  return f;
}

static char *read_file(FILE *f) {
  long n;
  char *buf;
  if(fseek(f, 0, SEEK_END) != 0) return 0;
  n = ftell(f);
  if(n < 0 || n > 1024 * 1024) return 0;
  rewind(f);
  buf = malloc((size_t)n + 1);
  if(!buf) return 0;
  if(n && fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf);
    return 0;
  }
  buf[n] = 0;
  return buf;
}

static void load_config(CFG *c) {
  cfg_defaults(c);
  const char *explicit_path = getenv("SOLOUA_BARK_CONFIG");
  char *dir = 0, *path = 0, *pi_path = 0;
  FILE *f = 0;
  if(explicit_path && *explicit_path) {
    path = dupstr(explicit_path);
    f = open_existing(path);
  } else {
    const char *home = getenv("HOME");
    dir = soloua_config_dir();
    path = dir ? join_path(dir, "bark-notify.json") : 0;
    f = open_existing(path);
  }
  free(dir);
  free(pi_path);
  if(!f) {
    free(path);
    return;
  }
  char *raw = read_file(f);
  fclose(f);
  free(path);
  if(!raw) return;
  json_object *o = json_tokener_parse(raw);
  free(raw);
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    return;
  }
  json_object *v = 0;
  if(json_object_object_get_ex(o, "enabled", &v) && v)
    c->enabled = json_object_get_boolean(v) ? 1 : 0;
  if(json_object_object_get_ex(o, "onSettled", &v) && v)
    c->on_settled = json_object_get_boolean(v) ? 1 : 0;
  if(json_object_object_get_ex(o, "showProject", &v) && v)
    c->show_project = json_object_get_boolean(v) ? 1 : 0;
  if(json_object_object_get_ex(o, "server", &v) && v &&
     json_object_get_type(v) == json_type_string) {
    free(c->server);
    c->server = dupstr(json_object_get_string(v));
  }
  if(json_object_object_get_ex(o, "key", &v) && v &&
     json_object_get_type(v) == json_type_string) {
    free(c->key);
    c->key = dupstr(json_object_get_string(v));
  }
  if(json_object_object_get_ex(o, "group", &v) && v &&
     json_object_get_type(v) == json_type_string) {
    free(c->group);
    c->group = dupstr(json_object_get_string(v));
  }
  if(json_object_object_get_ex(o, "minRunSeconds", &v) && v &&
     (json_object_get_type(v) == json_type_double ||
      json_object_get_type(v) == json_type_int)) {
    double d = json_object_get_double(v);
    c->min_run_seconds = d > 0 ? d : 0;
  }
  json_object_put(o);
}

/* Strip ANSI SGR/CSI sequences and collapse whitespace. */
static char *clean_text(const char *in) {
  size_t n = in ? strlen(in) : 0;
  char *out = malloc(n + 1);
  size_t i = 0, j = 0;
  int space = 0;
  if(!out) return dupstr("");
  while(i < n) {
    unsigned char ch = (unsigned char)in[i];
    if(ch == 0x1b && i + 1 < n && in[i + 1] == '[') {
      i += 2;
      while(i < n) {
        unsigned char f = (unsigned char)in[i++];
        if((f >= 'A' && f <= 'Z') || (f >= 'a' && f <= 'z') || f == '@' || f == '`')
          break;
      }
      continue;
    }
    if(isspace(ch)) {
      if(j > 0) space = 1;
      i++;
      continue;
    }
    if(space) {
      if(j + 1 < n + 1) out[j++] = ' ';
      space = 0;
    }
    out[j++] = (char)ch;
    i++;
  }
  out[j] = 0;
  return out;
}

/* Clip already-cleaned UTF-8 text to max bytes, adding an ellipsis if cut. */
static char *clip_clean(const char *clean, size_t max_bytes) {
  size_t n = clean ? strlen(clean) : 0;
  if(n <= max_bytes) return dupstr(clean ? clean : "");
  size_t cut = max_bytes > 3 ? max_bytes - 3 : 0;
  while(cut > 0 && ((unsigned char)clean[cut] & 0xc0) == 0x80) cut--;
  char *out = malloc(cut + 4);
  if(!out) return dupstr("");
  memcpy(out, clean, cut);
  memcpy(out + cut, "\xe2\x80\xa6", 4);
  return out;
}

static char *clean_clip(const char *in, size_t max_bytes) {
  char *c = clean_text(in);
  char *r = clip_clean(c, max_bytes);
  free(c);
  return r;
}

static const char *json_str(json_object *o, const char *key, const char *def) {
  json_object *v = 0;
  if(o && json_object_object_get_ex(o, key, &v) && v &&
     json_object_get_type(v) == json_type_string) {
    const char *s = json_object_get_string(v);
    return s ? s : def;
  }
  return def;
}

static int json_flag(json_object *o, const char *key, int def) {
  json_object *v = 0;
  if(o && json_object_object_get_ex(o, key, &v) && v &&
     json_object_get_type(v) == json_type_boolean)
    return json_object_get_boolean(v) ? 1 : 0;
  return def;
}

static double json_num(json_object *o, const char *key, double def) {
  json_object *v = 0;
  if(o && json_object_object_get_ex(o, key, &v) && v &&
     (json_object_get_type(v) == json_type_int ||
      json_object_get_type(v) == json_type_double)) {
    return json_object_get_double(v);
  }
  return def;
}

static char *basename_clean(const char *path) {
  if(!path) return dupstr("soloua");
  size_t n = strlen(path);
  while(n > 1 && path[n - 1] == '/') n--;
  size_t start = n;
  while(start > 0 && path[start - 1] != '/') start--;
  char *tmp = malloc(n - start + 1);
  if(!tmp) return dupstr("soloua");
  memcpy(tmp, path + start, n - start);
  tmp[n - start] = 0;
  char *c = clean_text(tmp);
  free(tmp);
  if(!c || !*c) {
    free(c);
    return dupstr("soloua");
  }
  return c;
}

static size_t discard_response(char *ptr, size_t size, size_t nmemb, void *userdata) {
  (void)ptr;
  (void)userdata;
  return size * nmemb;
}

static int post_json(const CFG *cfg, const char *payload) {
  CURL *curl = 0;
  struct curl_slist *headers = 0;
  char *base = dupstr(cfg->server);
  size_t blen;
  if(!base) return -1;
  blen = strlen(base);
  while(blen > 0 && base[blen - 1] == '/') base[--blen] = 0;
  curl_global_init(CURL_GLOBAL_DEFAULT);
  curl = curl_easy_init();
  if(!curl) {
    fprintf(stderr, "bark-notify: push failed: curl init failed\n");
    free(base);
    return -1;
  }
  char *escaped_key = curl_easy_escape(curl, cfg->key, 0);
  if(!escaped_key) escaped_key = dupstr("");
  size_t ulen = strlen(base) + strlen(escaped_key) + 2;
  char *url = malloc(ulen);
  if(!url) {
    fprintf(stderr, "bark-notify: push failed: out of memory\n");
    curl_free(escaped_key);
    curl_easy_cleanup(curl);
    free(base);
    return -1;
  }
  snprintf(url, ulen, "%s/%s", base, escaped_key);
  headers = curl_slist_append(headers, "Content-Type: application/json; charset=utf-8");
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(payload));
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_response);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 6000L);
  CURLcode rc = curl_easy_perform(curl);
  int ret = 0;
  if(rc != CURLE_OK) {
    fprintf(stderr, "bark-notify: push failed: %s\n", curl_easy_strerror(rc));
    ret = -1;
  } else {
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if(code < 200 || code >= 300) {
      fprintf(stderr, "bark-notify: push failed: HTTP %ld\n", code);
      ret = -1;
    }
  }
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  curl_global_cleanup();
  free(url);
  curl_free(escaped_key);
  free(base);
  return ret;
}

int soloua_hook_turn_end(const soloua_api *api, const char *ctx_json) {
  (void)api;
  CFG cfg;
  load_config(&cfg);
  if(!cfg.enabled || !cfg.on_settled || !cfg.key || !*cfg.key) {
    cfg_free(&cfg);
    return 0;
  }
  json_object *ctx = json_tokener_parse(ctx_json ? ctx_json : "{}");
  if(json_flag(ctx, "subagent", 0)) {
    if(ctx) json_object_put(ctx);
    cfg_free(&cfg);
    return 0;
  }
  const char *status = json_str(ctx, "status", "ok");
  const char *reply = json_str(ctx, "reply", "");
  const char *cwd = json_str(ctx, "cwd", "");
  const char *sname = json_str(ctx, "session_name", "");
  double duration_ms = json_num(ctx, "duration_ms", 0);
  if(duration_ms < cfg.min_run_seconds * 1000.0) {
    if(ctx) json_object_put(ctx);
    cfg_free(&cfg);
    return 0;
  }
  const char *kind = "任务结束";
  if(!strcmp(status, "error")) kind = "任务出错";
  else if(!strcmp(status, "interrupted")) kind = "任务中断";
  double minutes = duration_ms / 60000.0;
  char kind_buf[128];
  snprintf(kind_buf, sizeof kind_buf, "%s · %.1fm", kind, minutes);
  char *project = basename_clean(cwd);
  size_t tlen = strlen(kind_buf) + strlen(project) + 32;
  char *title = malloc(tlen);
  if(!title) {
    free(project);
    if(ctx) json_object_put(ctx);
    cfg_free(&cfg);
    return 0;
  }
  if(cfg.show_project) snprintf(title, tlen, "%s · soloua %s", project, kind_buf);
  else snprintf(title, tlen, "soloua %s", kind_buf);
  free(project);
  char *body = clean_clip(reply, 140);
  char *cwd_clean = clean_text(cwd);
  char *sname_clean = clean_text(sname);
  char *subtitle_raw = 0;
  if(sname_clean && *sname_clean) {
    size_t sl = strlen(cwd_clean) + strlen(sname_clean) + 4;
    subtitle_raw = malloc(sl);
    if(subtitle_raw) snprintf(subtitle_raw, sl, "%s · %s", cwd_clean, sname_clean);
  } else {
    subtitle_raw = dupstr(cwd_clean);
  }
  char *subtitle = clip_clean(subtitle_raw ? subtitle_raw : "", 120);
  free(subtitle_raw);
  free(cwd_clean);
  free(sname_clean);
  json_object *payload = json_object_new_object();
  if(payload) {
    json_object_object_add(payload, "title", json_object_new_string(title));
    json_object_object_add(payload, "subtitle", json_object_new_string(subtitle));
    json_object_object_add(payload, "body", json_object_new_string(body));
    json_object_object_add(payload, "copy", json_object_new_string(cwd));
    json_object_object_add(payload, "group", json_object_new_string(cfg.group ? cfg.group : "soloua"));
    json_object_object_add(payload, "level", json_object_new_string("active"));
    const char *js = json_object_to_json_string_ext(payload, JSON_C_TO_STRING_PLAIN);
    char *js_copy = dupstr(js ? js : "{}");
    json_object_put(payload);
    if(js_copy) {
      post_json(&cfg, js_copy);
      free(js_copy);
    }
  }
  free(title);
  free(body);
  free(subtitle);
  if(ctx) json_object_put(ctx);
  cfg_free(&cfg);
  return 0;
}
