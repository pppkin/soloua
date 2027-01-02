/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  raemote-notify for Soloua.

  Sends a Raemote push notification when a main-agent turn ends, so you know
  the agent is waiting for your next input. Subagent turn_end hooks are ignored. Tapping the notification opens the soloua-web
  catalog app in Raemote at a deep link for the active workspace and session.

  Build:
    cc -shared -fPIC -I../.. $(pkg-config --cflags json-c) \
       -o raemote-notify.so raemote-notify.c \
       $(pkg-config --libs json-c) -lcurl

  On macOS use -dynamiclib instead of -shared.

  Config lookup:
    1. $SOLOUA_RAEMOTE_CONFIG or ~/.raemote/config.toml for the [webhook]
       token, bind address, and enabled flag (shared with other Raemote tools).
    2. $SOLOUA_RAEMOTE_NOTIFY_CONFIG or <config dir>/raemote-notify.json for
       plugin options: enabled, minRunSeconds, app, device, showProject.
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
  "raemote-notify", "send a Raemote push notification when a main-agent turn ends",
  0, 10000
};

typedef struct {
  int enabled;
  int show_project;
  double min_run_seconds;
  char *app;
  char *device;
} CFG;

typedef struct {
  char *url;
  char *token;
} WEBHOOK;

static char *dupstr(const char *s) {
  size_t n;
  char *p;
  if(!s) s = "";
  n = strlen(s) + 1;
  p = malloc(n);
  if(p) memcpy(p, s, n);
  return p;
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

static char *home_path(const char *rel) {
  const char *home = getenv("HOME");
  if(!home || !*home) return 0;
  return join_path(home, rel);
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

static char *read_text_file(const char *path) {
  FILE *f;
  char *raw;
  if(!path || !*path) return 0;
  f = fopen(path, "rb");
  if(!f) return 0;
  raw = read_file(f);
  fclose(f);
  return raw;
}

static char *trim_ws(char *s) {
  char *e;
  while(*s == ' ' || *s == '\t') s++;
  e = s + strlen(s);
  while(e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
  return s;
}

static void strip_toml_value(char *v) {
  char *hash;
  char *e;
  if(*v == '"' || *v == '\'') {
    char q = *v;
    char *end = strchr(v + 1, q);
    if(end) *end = 0;
    memmove(v, v + 1, strlen(v + 1) + 1);
    return;
  }
  hash = strchr(v, '#');
  if(hash) *hash = 0;
  e = v + strlen(v);
  while(e > v && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
}

/* Reads [webhook] token/bind/enabled from the Raemote config. */
static int load_webhook(WEBHOOK *w) {
  const char *explicit_path = getenv("SOLOUA_RAEMOTE_CONFIG");
  char *path = 0;
  char *data = 0;
  char *token = 0, *bind = 0;
  int enabled = 1, in_webhook = 0;
  memset(w, 0, sizeof *w);
  if(explicit_path && *explicit_path) path = dupstr(explicit_path);
  else path = home_path(".raemote/config.toml");
  data = read_text_file(path);
  free(path);
  if(!data) return 0;
  {
    char *p = data;
    while(*p) {
      char *line = p;
      char *nl = strchr(p, '\n');
      if(nl) { *nl = 0; p = nl + 1; }
      else p += strlen(p);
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
      if(!strcmp(k, "token")) { free(token); token = dupstr(v); }
      else if(!strcmp(k, "bind")) { free(bind); bind = dupstr(v); }
      else if(!strcmp(k, "enabled"))
        enabled = strcmp(v, "false") != 0 && strcmp(v, "0") != 0;
    }
  }
  free(data);
  if(!enabled || !token || !*token) {
    free(token);
    free(bind);
    return 0;
  }
  {
    const char *hp = (bind && *bind) ? bind : "127.0.0.1:7789";
    size_t n = strlen(hp) + 32;
    w->url = malloc(n);
    if(!w->url) {
      free(token);
      free(bind);
      return 0;
    }
    if(!strncmp(hp, "0.0.0.0:", 8))
      snprintf(w->url, n, "http://127.0.0.1:%s/v1/notify", hp + 8);
    else if(!strncmp(hp, "[::]:", 5))
      snprintf(w->url, n, "http://127.0.0.1:%s/v1/notify", hp + 5);
    else snprintf(w->url, n, "http://%s/v1/notify", hp);
    w->token = token;
  }
  free(bind);
  return 1;
}

static void webhook_free(WEBHOOK *w) {
  free(w->url);
  free(w->token);
  memset(w, 0, sizeof *w);
}

static void cfg_defaults(CFG *c) {
  memset(c, 0, sizeof *c);
  c->enabled = 1;
  c->show_project = 1;
  c->min_run_seconds = 8.0;
  c->app = dupstr("soloua");
  c->device = dupstr("");
}

static void cfg_free(CFG *c) {
  free(c->app);
  free(c->device);
  memset(c, 0, sizeof *c);
}

static void load_config(CFG *c) {
  const char *explicit_path = getenv("SOLOUA_RAEMOTE_NOTIFY_CONFIG");
  char *dir = 0, *path = 0, *raw = 0;
  json_object *o = 0, *v = 0;
  cfg_defaults(c);
  if(explicit_path && *explicit_path) path = dupstr(explicit_path);
  else {
    dir = soloua_config_dir();
    path = dir ? join_path(dir, "raemote-notify.json") : 0;
  }
  free(dir);
  raw = read_text_file(path);
  free(path);
  if(!raw) return;
  o = json_tokener_parse(raw);
  free(raw);
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    return;
  }
  if(json_object_object_get_ex(o, "enabled", &v) && v)
    c->enabled = json_object_get_boolean(v) ? 1 : 0;
  if(json_object_object_get_ex(o, "showProject", &v) && v)
    c->show_project = json_object_get_boolean(v) ? 1 : 0;
  if(json_object_object_get_ex(o, "minRunSeconds", &v) && v &&
     (json_object_get_type(v) == json_type_double ||
      json_object_get_type(v) == json_type_int)) {
    double d = json_object_get_double(v);
    c->min_run_seconds = d > 0 ? d : 0;
  }
  if(json_object_object_get_ex(o, "app", &v) && v &&
     json_object_get_type(v) == json_type_string) {
    free(c->app);
    c->app = dupstr(json_object_get_string(v));
  }
  if(json_object_object_get_ex(o, "device", &v) && v &&
     json_object_get_type(v) == json_type_string) {
    free(c->device);
    c->device = dupstr(json_object_get_string(v));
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
    if(ch < 32 || ch == 127) {
      i++;
      continue;
    }
    if(space) {
      out[j++] = ' ';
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

/*
  Percent-encode a deep-link query value. Leave '/' and '.' literal: Raemote's
  path validator rejects '%2f' and '%2e' anywhere in a notification target path.
*/
static char *encode_query_value(const char *s) {
  static const char hex[] = "0123456789ABCDEF";
  size_t n = s ? strlen(s) : 0;
  char *out = malloc(n * 3 + 1);
  size_t j = 0;
  if(!out) return 0;
  for(size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
       (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '~' ||
       c == '.' || c == '/') {
      out[j++] = (char)c;
    } else {
      out[j++] = '%';
      out[j++] = hex[c >> 4];
      out[j++] = hex[c & 15];
    }
  }
  out[j] = 0;
  return out;
}

static char *build_deep_link(const char *cwd, const char *sid) {
  char *ws = encode_query_value(cwd ? cwd : "");
  char *ss = (sid && *sid) ? encode_query_value(sid) : 0;
  char *out;
  size_t need;
  if(!ws) {
    free(ss);
    return dupstr("/");
  }
  need = strlen(ws) + (ss ? strlen(ss) + 12 : 0) + 24;
  out = malloc(need);
  if(!out) {
    free(ws);
    free(ss);
    return dupstr("/");
  }
  if(ss) snprintf(out, need, "/?workspace=%s&session=%s", ws, ss);
  else snprintf(out, need, "/?workspace=%s", ws);
  free(ws);
  free(ss);
  if(strlen(out) > 2048 || strstr(out, "..")) {
    free(out);
    return dupstr("/");
  }
  return out;
}

static size_t discard_response(char *ptr, size_t size, size_t nmemb, void *userdata) {
  (void)ptr;
  (void)userdata;
  return size * nmemb;
}

static int post_webhook(const WEBHOOK *w, const char *payload) {
  CURL *curl;
  struct curl_slist *headers = 0;
  char auth[1024];
  CURLcode rc;
  int ret = 0;
  curl_global_init(CURL_GLOBAL_DEFAULT);
  curl = curl_easy_init();
  if(!curl) {
    fprintf(stderr, "raemote-notify: push failed: curl init failed\n");
    return -1;
  }
  snprintf(auth, sizeof auth, "Authorization: Bearer %s", w->token);
  headers = curl_slist_append(headers, "Content-Type: application/json; charset=utf-8");
  headers = curl_slist_append(headers, auth);
  curl_easy_setopt(curl, CURLOPT_URL, w->url);
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(payload));
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_response);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1500L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 4000L);
  rc = curl_easy_perform(curl);
  if(rc != CURLE_OK) {
    fprintf(stderr, "raemote-notify: push failed: %s\n", curl_easy_strerror(rc));
    ret = -1;
  } else {
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if(code < 200 || code >= 300) {
      fprintf(stderr, "raemote-notify: push failed: HTTP %ld\n", code);
      ret = -1;
    }
  }
  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  curl_global_cleanup();
  return ret;
}

int soloua_hook_turn_end(const soloua_api *api, const char *ctx_json) {
  (void)api;
  CFG cfg;
  WEBHOOK hook;
  json_object *ctx = 0, *payload = 0;
  char *title = 0, *content = 0, *path = 0, *body = 0;
  load_config(&cfg);
  if(!cfg.enabled) {
    cfg_free(&cfg);
    return 0;
  }
  if(!load_webhook(&hook)) {
    cfg_free(&cfg);
    return 0;
  }
  ctx = json_tokener_parse(ctx_json ? ctx_json : "{}");
  if(json_flag(ctx, "subagent", 0)) goto done;
  const char *status = json_str(ctx, "status", "ok");
  const char *reply = json_str(ctx, "reply", "");
  const char *cwd = json_str(ctx, "cwd", "");
  const char *sid = json_str(ctx, "session_id", "");
  double duration_ms = json_num(ctx, "duration_ms", 0);
  if(duration_ms < cfg.min_run_seconds * 1000.0) goto done;
  {
    const char *kind = "任务结束";
    char dur[32];
    char *project;
    size_t tlen;
    if(!strcmp(status, "error")) kind = "任务出错";
    else if(!strcmp(status, "interrupted")) kind = "任务中断";
    if(duration_ms >= 60000.0) snprintf(dur, sizeof dur, "%.1fm", duration_ms / 60000.0);
    else snprintf(dur, sizeof dur, "%.0fs", duration_ms / 1000.0);
    project = basename_clean(cwd);
    tlen = strlen(project) + strlen(kind) + strlen(dur) + 32;
    title = malloc(tlen);
    if(title) {
      if(cfg.show_project) snprintf(title, tlen, "%s · soloua %s · %s", project, kind, dur);
      else snprintf(title, tlen, "soloua %s · %s", kind, dur);
    }
    free(project);
    if(!title) goto done;
    content = clean_clip(reply, 140);
    if(!content || !*content) {
      free(content);
      content = dupstr("session ready");
    }
    path = build_deep_link(cwd, sid);
    payload = json_object_new_object();
    if(!payload || !path || !content) goto done;
    json_object_object_add(payload, "title", json_object_new_string(title));
    json_object_object_add(payload, "content", json_object_new_string(content));
    json_object_object_add(payload, "app",
                           json_object_new_string((cfg.app && *cfg.app) ? cfg.app : "soloua"));
    json_object_object_add(payload, "path", json_object_new_string(path));
    if(cfg.device && *cfg.device)
      json_object_object_add(payload, "device", json_object_new_string(cfg.device));
    body = dupstr(json_object_to_json_string_ext(payload, JSON_C_TO_STRING_PLAIN));
    if(body) post_webhook(&hook, body);
  }
done:
  free(body);
  if(payload) json_object_put(payload);
  free(title);
  free(content);
  free(path);
  if(ctx) json_object_put(ctx);
  webhook_free(&hook);
  cfg_free(&cfg);
  return 0;
}
