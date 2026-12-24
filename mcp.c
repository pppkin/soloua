/*
  Minimal MCP (Model Context Protocol) client for Soloua.
  Servers are configured in mcp.json (standard mcpServers object) and their
  tools are exposed to the model as mcp__<server>__<tool>. Transports: stdio
  (command/args/env) and Streamable HTTP (url/headers).
*/
#include "soloua.h"
#include <curl/curl.h>
#include <errno.h>
#include <ctype.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>

typedef struct {
  char *name;
  char *orig;
  char *desc;
  char *schema;
} MTOOL;

typedef struct {
  char *name;
  char *command;
  char *url;
  char **headers;
  int nheaders;
  char *session_id;
  char **args;
  int nargs;
  char **env;
  int nenv;
  pid_t pid;
  int in_fd, out_fd;
  int ready, failed;
  BUF rbuf;
  MTOOL *tools;
  int ntools;
} MSRV;

static MSRV *SRVS = 0;
static int NSRV = 0, CSRV = 0;
static int MCP_STARTED = 0;
static int RPC_ID = 0;

static void msvr_clear(MSRV *s) {
  if(!s) return;
  free(s->name);
  free(s->command);
  free(s->url);
  for(int i = 0; i < s->nheaders; i++) free(s->headers[i]);
  free(s->headers);
  free(s->session_id);
  for(int i = 0; i < s->nargs; i++) free(s->args[i]);
  free(s->args);
  for(int i = 0; i < s->nenv; i++) free(s->env[i]);
  free(s->env);
  for(int i = 0; i < s->ntools; i++) {
    free(s->tools[i].name);
    free(s->tools[i].orig);
    free(s->tools[i].desc);
    free(s->tools[i].schema);
  }
  free(s->tools);
  bfree(&s->rbuf);
  memset(s, 0, sizeof *s);
  s->in_fd = s->out_fd = -1;
}

static MSRV *msvr_find(const char *name) {
  for(int i = 0; i < NSRV; i++)
    if(SRVS[i].name && !strcmp(SRVS[i].name, name)) return &SRVS[i];
  return 0;
}

static MSRV *msvr_get(void) {
  if(NSRV == CSRV) {
    CSRV = CSRV ? CSRV * 2 : 4;
    SRVS = realloc(SRVS, (size_t)CSRV * sizeof *SRVS);
    memset(SRVS + NSRV, 0, (size_t)(CSRV - NSRV) * sizeof *SRVS);
  }
  MSRV *s = &SRVS[NSRV++];
  memset(s, 0, sizeof *s);
  s->in_fd = s->out_fd = -1;
  return s;
}

static void msvr_add_arg(MSRV *s, const char *v) {
  s->args = realloc(s->args, (size_t)(s->nargs + 1) * sizeof *s->args);
  s->args[s->nargs++] = xstrdup(v ? v : "");
}

static void msvr_add_env(MSRV *s, const char *k, const char *v) {
  BUF b; bg(&b);
  bf(&b, "%s=%s", k ? k : "", v ? v : "");
  s->env = realloc(s->env, (size_t)(s->nenv + 1) * sizeof *s->env);
  s->env[s->nenv++] = b.p ? b.p : xstrdup("");
}

static void parse_mcp_json(const char *path) {
  if(!path || !*path) return;
  size_t len = 0;
  int err = 0;
  char *data = read_file_all(path, &len, &err);
  if(!data) return;
  json_object *root = json_tokener_parse(data);
  free(data);
  if(!root || json_object_get_type(root) != json_type_object) {
    if(root) json_object_put(root);
    fprintf(stderr, "soloua: %s: invalid MCP config\n", path);
    return;
  }
  json_object *servers = G(root, "mcpServers");
  if(!servers) servers = G(root, "mcp_servers");
  if(servers && json_object_get_type(servers) == json_type_object) {
    json_object_object_foreach(servers, name, ent) {
      if(!ent || json_object_get_type(ent) != json_type_object) continue;
      const char *cmd = GS(ent, "command");
      const char *url = GS(ent, "url");
      if((!cmd || !*cmd) && (!url || !*url)) continue;
      MSRV *s = msvr_find(name);
      if(s) {
        if(s->pid > 0 || s->ready) continue;
        msvr_clear(s);
      } else s = msvr_get();
      s->name = xstrdup(name);
      if(url && *url) s->url = xstrdup(url);
      else s->command = xstrdup(cmd);
      json_object *hdrs = G(ent, "headers");
      if(hdrs && json_object_get_type(hdrs) == json_type_object) {
        json_object_object_foreach(hdrs, hk, hv) {
          if(!hv) continue;
          const char *val = json_object_get_type(hv) == json_type_string
            ? json_object_get_string(hv)
            : json_object_to_json_string_ext(hv, JSON_C_TO_STRING_PLAIN);
          BUF hb; bg(&hb);
          bf(&hb, "%s: %s", hk ? hk : "", val ? val : "");
          s->headers = realloc(s->headers, (size_t)(s->nheaders + 1) * sizeof *s->headers);
          s->headers[s->nheaders++] = hb.p ? hb.p : xstrdup("");
        }
      }
      s->in_fd = s->out_fd = -1;
      json_object *args = G(ent, "args");
      if(args && json_object_get_type(args) == json_type_array) {
        for(size_t i = 0; i < json_object_array_length(args); i++) {
          json_object *a = json_object_array_get_idx(args, (int)i);
          if(!a) continue;
          if(json_object_get_type(a) == json_type_string) msvr_add_arg(s, json_object_get_string(a));
          else msvr_add_arg(s, json_object_to_json_string_ext(a, JSON_C_TO_STRING_PLAIN));
        }
      } else if(GS(ent, "args")) {
        msvr_add_arg(s, GS(ent, "args"));
      }
      json_object *env = G(ent, "env");
      if(env && json_object_get_type(env) == json_type_object) {
        json_object_object_foreach(env, ek, ev) {
          if(!ev) continue;
          const char *val = json_object_get_type(ev) == json_type_string
            ? json_object_get_string(ev)
            : json_object_to_json_string_ext(ev, JSON_C_TO_STRING_PLAIN);
          msvr_add_env(s, ek, val);
        }
      }
    }
  }
  json_object_put(root);
}

static void load_all_configs(void) {
  char cwd[4096] = "";
  if(!getcwd(cwd, sizeof cwd)) strcpy(cwd, ".");
  char *cdir = config_dir();
  if(cdir) {
    char *p = path_join(cdir, "mcp.json");
    parse_mcp_json(p);
    free(p);
    free(cdir);
  }
  char *root = find_git_root(cwd);
  if(root) {
    char *p1 = path_join(root, ".mcp.json");
    char *p2 = path_join(root, ".soloua/mcp.json");
    parse_mcp_json(p1);
    if(strcmp(p1, p2)) parse_mcp_json(p2);
    free(p1);
    free(p2);
    free(root);
  }
  char *c1 = path_join(cwd, ".mcp.json");
  char *c2 = path_join(cwd, ".soloua/mcp.json");
  parse_mcp_json(c1);
  if(strcmp(c1, c2)) parse_mcp_json(c2);
  free(c1);
  free(c2);
  const char *override = getenv("SOLOUA_MCP_CONFIG");
  if(override && *override) parse_mcp_json(override);
}

/* Streamable HTTP transport: POST JSON-RPC to s->url, accept application/json
   or text/event-stream responses, and carry Mcp-Session-Id when issued. */
typedef struct {
  BUF *body;
  char *session;
} HCTX;

static size_t http_wcb(void *data, size_t size, size_t nmemb, void *user) {
  HCTX *h = (HCTX *)user;
  ba(h->body, (const char *)data, size * nmemb);
  return size * nmemb;
}

static size_t http_hcb(void *data, size_t size, size_t nmemb, void *user) {
  HCTX *h = (HCTX *)user;
  size_t n = size * nmemb;
  const char *p = (const char *)data;
  const char *key = "mcp-session-id:";
  size_t kl = strlen(key);
  if(n > kl && strncasecmp(p, key, kl) == 0) {
    const char *v = p + kl, *e = p + n;
    while(v < e && (*v == ' ' || *v == '\t')) v++;
    while(e > v && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t')) e--;
    free(h->session);
    h->session = xstrndup(v, (size_t)(e - v));
  }
  return n;
}

static json_object *pick_response(json_object *msg, int id) {
  if(!msg) return 0;
  if(json_object_get_type(msg) == json_type_array) {
    for(size_t i = 0; i < json_object_array_length(msg); i++) {
      json_object *it = json_object_array_get_idx(msg, (int)i);
      if(it && json_object_get_type(it) == json_type_object && GN(it, "id", -1) == id)
        return json_object_get(it);
    }
    return 0;
  }
  if(json_object_get_type(msg) == json_type_object && GN(msg, "id", -1) == id)
    return json_object_get(msg);
  return 0;
}

static json_object *parse_sse_response(const char *body, size_t n, int id) {
  BUF data; bg(&data);
  json_object *found = 0;
  size_t i = 0;
  while(i <= n) {
    size_t start = i;
    while(i < n && body[i] != '\n') i++;
    size_t len = i - start;
    if(len && body[start + len - 1] == '\r') len--;
    const char *line = body + start;
    if(len == 0) {
      if(data.n) {
        json_object *msg = json_tokener_parse(data.p);
        found = pick_response(msg, id);
        if(msg) json_object_put(msg);
        data.n = 0;
        if(data.p) data.p[0] = 0;
        if(found) break;
      }
    } else if(len >= 5 && !strncmp(line, "data:", 5)) {
      const char *d = line + 5;
      size_t dl = len - 5;
      if(dl && *d == ' ') { d++; dl--; }
      if(data.n) ba(&data, "\n", 1);
      ba(&data, d, dl);
    }
    if(i == n) break;
    i++;
  }
  if(!found && data.n) {
    json_object *msg = json_tokener_parse(data.p);
    found = pick_response(msg, id);
    if(msg) json_object_put(msg);
  }
  bfree(&data);
  return found;
}

static int http_post(MSRV *s, json_object *req, double timeout, int want_resp,
                     int id, json_object **out, char **err) {
  if(err) *err = 0;
  if(out) *out = 0;
  CURL *c = curl_easy_init();
  if(!c) {
    if(err) *err = xstrdup("curl init failed");
    return 0;
  }
  BUF body; bg(&body);
  HCTX h; memset(&h, 0, sizeof h);
  h.body = &body;
  struct curl_slist *hd = 0;
  hd = curl_slist_append(hd, "Content-Type: application/json");
  hd = curl_slist_append(hd, "Accept: application/json, text/event-stream");
  hd = curl_slist_append(hd, "MCP-Protocol-Version: 2025-06-18");
  if(s->session_id && *s->session_id) {
    BUF sb; bg(&sb);
    bf(&sb, "Mcp-Session-Id: %s", s->session_id);
    hd = curl_slist_append(hd, sb.p);
    bfree(&sb);
  }
  for(int i = 0; i < s->nheaders; i++) hd = curl_slist_append(hd, s->headers[i]);
  const char *js = json_object_to_json_string_ext(req, JSON_C_TO_STRING_PLAIN);
  long ms = (long)(timeout * 1000.0);
  if(ms < 1) ms = 1;
  curl_easy_setopt(c, CURLOPT_URL, s->url);
  curl_easy_setopt(c, CURLOPT_POST, 1L);
  curl_easy_setopt(c, CURLOPT_HTTPHEADER, hd);
  curl_easy_setopt(c, CURLOPT_POSTFIELDS, js ? js : "{}");
  curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(js ? js : "{}"));
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, http_wcb);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &h);
  curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, http_hcb);
  curl_easy_setopt(c, CURLOPT_HEADERDATA, &h);
  curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, ms);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  CURLcode e = curl_easy_perform(c);
  long sc = 0;
  char *ctype = 0;
  if(e == CURLE_OK) {
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &sc);
    curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &ctype);
  }
  int ok = 0;
  if(e != CURLE_OK) {
    if(err) *err = xstrdup(e == CURLE_OPERATION_TIMEDOUT ? "timed out" : curl_easy_strerror(e));
  } else if(sc < 200 || sc >= 300) {
    if(err) {
      BUF eb; bg(&eb);
      bf(&eb, "HTTP %ld", sc);
      *err = eb.p ? eb.p : xstrdup("HTTP error");
    }
  } else {
    ok = 1;
  }
  if(ok && h.session && *h.session) {
    free(s->session_id);
    s->session_id = xstrdup(h.session);
  }
  if(ok && want_resp) {
    json_object *resp = 0;
    const char *bp = body.p ? body.p : "";
    int sse = (ctype && strstr(ctype, "text/event-stream")) ||
              !strncmp(bp, "data:", 5) || !strncmp(bp, "event:", 6);
    if(sse) {
      resp = parse_sse_response(bp, body.n, id);
    } else if(body.n) {
      json_object *msg = json_tokener_parse(bp);
      resp = pick_response(msg, id);
      if(msg) json_object_put(msg);
    }
    if(!resp) {
      if(err) *err = xstrdup(body.n ? "invalid response" : "empty response");
      ok = 0;
    } else if(out) *out = resp;
    else json_object_put(resp);
  }
  free(h.session);
  bfree(&body);
  if(hd) curl_slist_free_all(hd);
  curl_easy_cleanup(c);
  return ok;
}

static int send_line(MSRV *s, const char *line) {
  size_t len = strlen(line), off = 0;
  while(off < len) {
    ssize_t n = write(s->in_fd, line + off, len - off);
    if(n > 0) off += (size_t)n;
    else if(n < 0 && errno == EINTR) continue;
    else return -1;
  }
  char nl = '\n';
  while(write(s->in_fd, &nl, 1) < 0 && errno == EINTR) {}
  return 0;
}

static void send_json(MSRV *s, json_object *o) {
  const char *j = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  if(j) send_line(s, j);
}

static int read_line_timeout(MSRV *s, double deadline, char **out) {
  for(;;) {
    if(s->rbuf.p) {
      char *nl = memchr(s->rbuf.p, '\n', s->rbuf.n);
      if(nl) {
        size_t ll = (size_t)(nl - s->rbuf.p);
        char *line = xstrndup(s->rbuf.p, ll);
        if(ll && line[ll - 1] == '\r') line[ll - 1] = 0;
        size_t used = ll + 1;
        memmove(s->rbuf.p, s->rbuf.p + used, s->rbuf.n - used);
        s->rbuf.n -= used;
        s->rbuf.p[s->rbuf.n] = 0;
        *out = line;
        return 1;
      }
    }
    double now = now_mono();
    if(now >= deadline) return 0;
    int ms = (int)((deadline - now) * 1000.0);
    if(ms < 0) ms = 0;
    if(ms > 1000) ms = 1000;
    struct pollfd pfd;
    pfd.fd = s->out_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, ms);
    if(pr < 0) {
      if(errno == EINTR) continue;
      return -1;
    }
    if(pr == 0) continue;
    char tmp[4096];
    ssize_t n = read(s->out_fd, tmp, sizeof tmp);
    if(n > 0) ba(&s->rbuf, tmp, (size_t)n);
    else if(n == 0) return -1;
    else if(errno != EINTR && errno != EAGAIN) return -1;
  }
}

static json_object *rpc_request(MSRV *s, const char *method, json_object *params, double timeout, char **err) {
  if(err) *err = 0;
  int id = ++RPC_ID;
  json_object *req = json_object_new_object();
  A(req, "jsonrpc", S("2.0"));
  A(req, "id", N(id));
  A(req, "method", S(method));
  A(req, "params", params ? json_object_get(params) : json_object_new_object());
  if(s->url && *s->url) {
    json_object *resp = 0;
    int ok = http_post(s, req, timeout, 1, id, &resp, err);
    json_object_put(req);
    return ok ? resp : 0;
  }
  send_json(s, req);
  json_object_put(req);
  double deadline = now_mono() + timeout;
  for(;;) {
    char *line = 0;
    int r = read_line_timeout(s, deadline, &line);
    if(r == 0) {
      if(err) *err = xstrdup("timed out");
      return 0;
    }
    if(r < 0) {
      if(err) *err = xstrdup("connection closed");
      return 0;
    }
    json_object *msg = line ? json_tokener_parse(line) : 0;
    free(line);
    if(!msg) continue;
    if(json_object_get_type(msg) != json_type_object) { json_object_put(msg); continue; }
    json_object *idv = G(msg, "id");
    int has_id = idv && (json_object_get_type(idv) == json_type_int || json_object_get_type(idv) == json_type_double);
    if(has_id && GN(msg, "id", -1) == id) return msg;
    if(G(msg, "method") && idv) {
      json_object *resp = json_object_new_object();
      A(resp, "jsonrpc", S("2.0"));
      A(resp, "id", json_object_get(idv));
      json_object *e = json_object_new_object();
      A(e, "code", N(-32601));
      A(e, "message", S("method not supported by soloua MCP client"));
      A(resp, "error", e);
      send_json(s, resp);
      json_object_put(resp);
    }
    json_object_put(msg);
  }
}

static void send_notification(MSRV *s, const char *method, json_object *params) {
  json_object *req = json_object_new_object();
  A(req, "jsonrpc", S("2.0"));
  A(req, "method", S(method));
  if(params) A(req, "params", json_object_get(params));
  if(s->url && *s->url) {
    char *err = 0;
    http_post(s, req, 15.0, 0, 0, 0, &err);
    free(err);
  } else send_json(s, req);
  json_object_put(req);
}

static void stop_server(MSRV *s) {
  if(s->in_fd >= 0) { close(s->in_fd); s->in_fd = -1; }
  if(s->out_fd >= 0) { close(s->out_fd); s->out_fd = -1; }
  if(s->pid <= 0) return;
  kill(-s->pid, SIGTERM);
  kill(s->pid, SIGTERM);
  int st = 0;
  for(int i = 0; i < 20; i++) {
    if(waitpid(s->pid, &st, WNOHANG) == s->pid) { s->pid = 0; return; }
    struct timespec ts = { 0, 10000000 };
    nanosleep(&ts, 0);
  }
  kill(-s->pid, SIGKILL);
  kill(s->pid, SIGKILL);
  waitpid(s->pid, &st, 0);
  s->pid = 0;
}

static void fail_server(MSRV *s, const char *msg) {
  fprintf(stderr, "soloua: mcp server \"%s\": %s\n", s->name, msg ? msg : "failed");
  s->failed = 1;
  s->ready = 0;
  stop_server(s);
}

static void sanitize_name(char *dst, size_t n, const char *src, size_t max) {
  size_t j = 0;
  if(max + 1 > n) max = n - 1;
  for(const char *p = src ? src : ""; *p && j < max; p++) {
    unsigned char c = (unsigned char)*p;
    dst[j++] = (isalnum(c) || c == '_') ? (char)c : '_';
  }
  dst[j] = 0;
}

static char *build_exposed(const char *server, const char *tool) {
  char sv[24], tl[48], out[96];
  sanitize_name(sv, sizeof sv, server, 18);
  sanitize_name(tl, sizeof tl, tool, 36);
  if(!*sv) snprintf(sv, sizeof sv, "server");
  if(!*tl) snprintf(tl, sizeof tl, "tool");
  snprintf(out, sizeof out, "mcp__%s__%s", sv, tl);
  return xstrdup(out);
}

static void add_mcp_tool(MSRV *s, const char *orig, const char *desc, const char *schema) {
  MTOOL *t = &s->tools[s->ntools];
  t->orig = xstrdup(orig);
  t->name = build_exposed(s->name, orig);
  t->desc = xstrdup(desc ? desc : "");
  t->schema = xstrdup(schema ? schema : "{\"type\":\"object\",\"properties\":{}}");
  s->ntools++;
}

static int load_server_tools(MSRV *s) {
  char *cursor = 0;
  for(int page = 0; page < 100; page++) {
    json_object *params = json_object_new_object();
    if(cursor) A(params, "cursor", S(cursor));
    char *err = 0;
    json_object *resp = rpc_request(s, "tools/list", params, 15.0, &err);
    json_object_put(params);
    free(cursor);
    cursor = 0;
    if(!resp) {
      char msg[256];
      snprintf(msg, sizeof msg, "tools/list failed: %s", err ? err : "unknown error");
      free(err);
      fail_server(s, msg);
      return 0;
    }
    json_object *errv = G(resp, "error");
    if(errv) {
      const char *m = GS(errv, "message");
      char msg[256];
      snprintf(msg, sizeof msg, "tools/list error: %s", m ? m : "unknown error");
      json_object_put(resp);
      fail_server(s, msg);
      return 0;
    }
    json_object *result = G(resp, "result");
    json_object *tools = result ? G(result, "tools") : 0;
    if(tools && json_object_get_type(tools) == json_type_array) {
      for(size_t i = 0; i < json_object_array_length(tools); i++) {
        json_object *t = json_object_array_get_idx(tools, (int)i);
        if(!t || json_object_get_type(t) != json_type_object) continue;
        const char *name = GS(t, "name");
        if(!name || !*name) continue;
        const char *desc = GS(t, "description");
        json_object *schema_obj = G(t, "inputSchema");
        json_object *sc = (schema_obj && json_object_get_type(schema_obj) == json_type_object)
          ? json_object_get(schema_obj)
          : json_tokener_parse("{\"type\":\"object\",\"properties\":{}}");
        if(!sc) sc = json_object_new_object();
        if(!G(sc, "type")) A(sc, "type", S("object"));
        const char *sj = json_object_to_json_string_ext(sc, JSON_C_TO_STRING_PLAIN);
        s->tools = realloc(s->tools, (size_t)(s->ntools + 1) * sizeof *s->tools);
        memset(&s->tools[s->ntools], 0, sizeof *s->tools);
        add_mcp_tool(s, name, desc, sj ? sj : "{}");
        json_object_put(sc);
      }
    }
    const char *next = result ? GS(result, "nextCursor") : 0;
    if(next && *next) cursor = xstrdup(next);
    json_object_put(resp);
    if(!cursor) break;
  }
  return 1;
}

static int server_initialize(MSRV *s) {
  json_object *params = json_object_new_object();
  A(params, "protocolVersion", S("2025-06-18"));
  A(params, "capabilities", json_object_new_object());
  json_object *info = json_object_new_object();
  A(info, "name", S("soloua"));
  A(info, "version", S(SOLOUA_VERSION));
  A(params, "clientInfo", info);
  char *err = 0;
  json_object *resp = rpc_request(s, "initialize", params, 15.0, &err);
  json_object_put(params);
  if(!resp) {
    char msg[256];
    snprintf(msg, sizeof msg, "initialize failed: %s", err ? err : "unknown error");
    free(err);
    fail_server(s, msg);
    return 0;
  }
  json_object *errv = G(resp, "error");
  if(errv) {
    const char *m = GS(errv, "message");
    char msg[256];
    snprintf(msg, sizeof msg, "initialize error: %s", m ? m : "unknown error");
    json_object_put(resp);
    fail_server(s, msg);
    return 0;
  }
  json_object_put(resp);
  send_notification(s, "notifications/initialized", 0);
  return load_server_tools(s);
}

static int start_server(MSRV *s) {
  if(!s || s->failed) return 0;
  if(s->ready) return 1;
  if(s->url && *s->url) {
    s->in_fd = s->out_fd = -1;
    s->pid = 0;
    s->ready = 1;
    s->failed = 0;
    return server_initialize(s);
  }
  if(!s->command) return 0;
  int pin[2] = { -1, -1 }, pout[2] = { -1, -1 };
  if(pipe(pin) || pipe(pout)) {
    if(pin[0] >= 0) close(pin[0]);
    if(pin[1] >= 0) close(pin[1]);
    if(pout[0] >= 0) close(pout[0]);
    if(pout[1] >= 0) close(pout[1]);
    fail_server(s, "pipe failed");
    return 0;
  }
  pid_t pid = fork();
  if(pid < 0) {
    close(pin[0]); close(pin[1]); close(pout[0]); close(pout[1]);
    fail_server(s, "fork failed");
    return 0;
  }
  if(pid == 0) {
    close(pin[1]);
    close(pout[0]);
    for(int i = 0; i < NSRV; i++) {
      if(SRVS[i].in_fd >= 0) close(SRVS[i].in_fd);
      if(SRVS[i].out_fd >= 0) close(SRVS[i].out_fd);
    }
    setpgid(0, 0);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    dup2(pin[0], 0);
    dup2(pout[1], 1);
    close(pin[0]);
    close(pout[1]);
    for(int i = 0; i < s->nenv; i++) {
      char *eq = strchr(s->env[i], '=');
      if(eq) {
        *eq = 0;
        setenv(s->env[i], eq + 1, 1);
        *eq = '=';
      }
    }
    char **av = calloc((size_t)(s->nargs + 2), sizeof *av);
    if(!av) _exit(127);
    av[0] = s->command;
    for(int i = 0; i < s->nargs; i++) av[i + 1] = s->args[i];
    av[s->nargs + 1] = 0;
    execvp(s->command, av);
    fprintf(stderr, "soloua: mcp server \"%s\": exec %s: %s\n", s->name, s->command, strerror(errno));
    _exit(127);
  }
  close(pin[0]);
  close(pout[1]);
  setpgid(pid, pid);
  s->pid = pid;
  s->in_fd = pin[1];
  s->out_fd = pout[0];
  s->ready = 1;
  s->failed = 0;
  bg(&s->rbuf);
  return server_initialize(s);
}

void mcp_init(void) {
  if(MCP_STARTED) return;
  MCP_STARTED = 1;
  atexit(mcp_shutdown);
  load_all_configs();
  for(int i = 0; i < NSRV; i++) start_server(&SRVS[i]);
}

void mcp_shutdown(void) {
  if(!MCP_STARTED) return;
  MCP_STARTED = 0;
  for(int i = 0; i < NSRV; i++) {
    stop_server(&SRVS[i]);
    msvr_clear(&SRVS[i]);
  }
  free(SRVS);
  SRVS = 0;
  NSRV = CSRV = 0;
}

static MTOOL *tool_at(int idx, MSRV **srv_out) {
  int k = 0;
  for(int i = 0; i < NSRV; i++) {
    for(int j = 0; j < SRVS[i].ntools; j++) {
      if(k == idx) {
        if(srv_out) *srv_out = &SRVS[i];
        return &SRVS[i].tools[j];
      }
      k++;
    }
  }
  return 0;
}

int mcp_tool_count(void) {
  int n = 0;
  for(int i = 0; i < NSRV; i++) n += SRVS[i].ntools;
  return n;
}

const char *mcp_tool_name(int idx) {
  MTOOL *t = tool_at(idx, 0);
  return t ? t->name : 0;
}

const char *mcp_tool_description(int idx) {
  MTOOL *t = tool_at(idx, 0);
  return t ? t->desc : 0;
}

const char *mcp_tool_params_json(int idx) {
  MTOOL *t = tool_at(idx, 0);
  return t ? t->schema : 0;
}

int mcp_is_tool(const char *name) {
  if(!name || !*name) return 0;
  int n = mcp_tool_count();
  for(int i = 0; i < n; i++) {
    const char *tn = mcp_tool_name(i);
    if(tn && !strcmp(tn, name)) return 1;
  }
  return 0;
}

static MTOOL *find_tool(const char *name, MSRV **srv_out) {
  for(int i = 0; i < NSRV; i++) {
    for(int j = 0; j < SRVS[i].ntools; j++) {
      if(!strcmp(SRVS[i].tools[j].name, name)) {
        if(srv_out) *srv_out = &SRVS[i];
        return &SRVS[i].tools[j];
      }
    }
  }
  return 0;
}

void mcp_call_tool(const char *name, json_object *args, TOOLRES *res) {
  MSRV *s = 0;
  MTOOL *t = find_tool(name, &s);
  if(!s || !t) {
    BUF b; bg(&b);
    bf(&b, "MCP tool not found: %s", name ? name : "?");
    res->text = b.p ? b.p : xstrdup("MCP tool not found");
    res->is_error = 1;
    return;
  }
  if(!s->ready && !start_server(s)) {
    BUF b; bg(&b);
    bf(&b, "MCP server \"%s\" is unavailable", s->name);
    res->text = b.p ? b.p : xstrdup("MCP server unavailable");
    res->is_error = 1;
    return;
  }
  json_object *params = json_object_new_object();
  A(params, "name", S(t->orig));
  A(params, "arguments", args && json_object_get_type(args) == json_type_object
      ? json_object_get(args) : json_object_new_object());
  double timeout = TO > 0 ? (double)TO : 600.0;
  char *err = 0;
  json_object *resp = rpc_request(s, "tools/call", params, timeout, &err);
  json_object_put(params);
  if(!resp) {
    BUF b; bg(&b);
    bf(&b, "MCP call %s failed: %s", name, err ? err : "unknown error");
    free(err);
    res->text = b.p ? b.p : xstrdup("MCP call failed");
    res->is_error = 1;
    return;
  }
  json_object *errv = G(resp, "error");
  if(errv) {
    const char *m = GS(errv, "message");
    BUF b; bg(&b);
    bf(&b, "MCP error (%s/%s): %s", s->name, t->orig, m ? m : "unknown error");
    json_object_put(resp);
    res->text = b.p ? b.p : xstrdup("MCP error");
    res->is_error = 1;
    return;
  }
  json_object *result = G(resp, "result");
  if(!result || json_object_get_type(result) != json_type_object) {
    json_object_put(resp);
    res->text = xstrdup("MCP call returned no result");
    res->is_error = 1;
    return;
  }
  int iserr = GB(result, "isError", 0);
  BUF out; bg(&out);
  json_object *content = G(result, "content");
  if(content && json_object_get_type(content) == json_type_array) {
    for(size_t i = 0; i < json_object_array_length(content); i++) {
      json_object *item = json_object_array_get_idx(content, (int)i);
      if(!item || json_object_get_type(item) != json_type_object) continue;
      const char *type = GS(item, "type");
      if(type && !strcmp(type, "text")) {
        const char *txt = GS(item, "text");
        if(txt) {
          if(out.n) ba(&out, "\n", 1);
          bs(&out, txt);
        }
      } else if(type && !strcmp(type, "image")) {
        const char *mime = GS(item, "mimeType");
        if(out.n) ba(&out, "\n", 1);
        bf(&out, "[image content omitted%s%s]", mime ? ": " : "", mime ? mime : "");
      } else {
        const char *js = json_object_to_json_string_ext(item, JSON_C_TO_STRING_PLAIN);
        if(js) {
          if(out.n) ba(&out, "\n", 1);
          bs(&out, js);
        }
      }
    }
  }
  if(!out.n) {
    json_object *sc = G(result, "structuredContent");
    const char *js = json_object_to_json_string_ext(sc ? sc : result, JSON_C_TO_STRING_PLAIN);
    if(js) bs(&out, js);
  }
  json_object_put(resp);
  if(!out.n) bs(&out, "(no output)");
  res->text = out.p;
  res->is_error = iserr;
}

void mcp_list_info(void) {
  if(NSRV == 0) {
    puts("(no MCP servers configured)");
    return;
  }
  for(int i = 0; i < NSRV; i++) {
    MSRV *s = &SRVS[i];
    printf("%s\t%s\t%d tools%s\n", s->name,
           s->url ? s->url : (s->command ? s->command : ""), s->ntools,
           s->failed ? " (failed)" : "");
    for(int j = 0; j < s->ntools; j++)
      printf("  %s -> %s\n", s->tools[j].name, s->tools[j].orig);
  }
}
