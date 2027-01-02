/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: HTTP provider calls, streaming parser and request body.
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <errno.h>
#include <sys/wait.h>
#include <curl/curl.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* HTTP provider shim (OpenAI-compatible /chat/completions and /models)      */

/* Total response bytes accepted from one provider call. */
#define MAX_HTTP_BYTES ((size_t)64 * 1024 * 1024)

static size_t wcb(void *c, size_t s, size_t n, void *u) {
  BUF *b = u;
  size_t len = s * n;
  if(b->n + len > MAX_HTTP_BYTES) return 0; /* aborts the transfer */
  ba(b, c, len);
  return len;
}

/* Adds "name: value"; values carrying a line break would inject headers. */
static void hdr_add(struct curl_slist **h, const char *name, const char *value) {
  if(!name || !*name || !value || strpbrk(value, "\r\n")) return;
  BUF b; bg(&b);
  bf(&b, "%s: %s", name, value);
  *h = curl_slist_append(*h, b.p);
  bfree(&b);
}

static struct curl_slist *provider_headers(const char *accept) {
  struct curl_slist *h = 0;
  h = curl_slist_append(h, "Content-Type: application/json");
  hdr_add(&h, "Accept", accept ? accept : "application/json");
  hdr_add(&h, "User-Agent", (UA && *UA) ? UA : DEFAULT_USER_AGENT);
  if(SESS_HDR && *SESS_HDR && SSN) {
    const char *sid = GS(SSN, "session_id");
    if(sid && *sid) hdr_add(&h, SESS_HDR, sid);
  }
  if(KEY && *KEY) {
    BUF b; bg(&b);
    bf(&b, "Bearer %s", KEY);
    hdr_add(&h, "Authorization", b.p);
    bfree(&b);
  }
  return h;
}

static void hc(const char *m, const char *p, const char *body, int w) {
  CURL *c;
  struct curl_slist *h = 0;
  BUF b; bg(&b);
  json_object *r;
  const char *j;
  CURLcode e;
  long sc = 0;
  char url[4096];
  curl_global_init(CURL_GLOBAL_DEFAULT);
  c = curl_easy_init();
  snprintf(url, sizeof url, "%s%s", EP, p);
  h = provider_headers("application/json");
  if(c) {
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, m);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, wcb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    if(body && *body) {
      curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
      curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    }
    e = curl_easy_perform(c);
    if(e == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &sc);
  } else e = CURLE_FAILED_INIT;
  r = json_object_new_object();
  A(r, "status", N(e == CURLE_OK ? (int)sc : 599));
  A(r, "success", B(e == CURLE_OK && sc >= 200 && sc < 300));
  A(r, "content", S(e == CURLE_OK && b.p ? b.p : ""));
  if(e != CURLE_OK) A(r, "error", S(curl_easy_strerror(e)));
  j = json_object_to_json_string_ext(r, JSON_C_TO_STRING_PLAIN);
  if(j) write_all(w, j, strlen(j));
  free(b.p);
  json_object_put(r);
  if(c) curl_easy_cleanup(c);
  if(h) curl_slist_free_all(h);
  curl_global_cleanup();
  close(w);
  COV_DUMP();
  _exit(0);
}

typedef struct {
  long status;
  char ctype[160];
  int sent;
  int w;
} HRESP;

static void stream_meta(int w, long status, const char *ctype, const char *err) {
  json_object *o = json_object_new_object();
  const char *j;
  A(o, "status", N((int)status));
  A(o, "content_type", S(ctype ? ctype : ""));
  if(err && *err) A(o, "error", S(err));
  j = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  if(j) { write_all(w, j, strlen(j)); write_all(w, "\n", 1); }
  json_object_put(o);
}

static void stream_error_event(int w, const char *msg) {
  json_object *o = json_object_new_object(), *e = json_object_new_object();
  const char *j;
  BUF b; bg(&b);
  A(e, "message", S(msg ? msg : "stream error"));
  A(o, "error", e);
  j = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  if(j) {
    bs(&b, "\ndata: ");
    bs(&b, j);
    bs(&b, "\n\n");
    write_all(w, b.p, b.n);
  }
  bfree(&b);
  json_object_put(o);
}

static size_t shdr(void *c, size_t s, size_t n, void *u) {
  HRESP *h = u;
  size_t len = s * n;
  char line[512];
  size_t k = len < sizeof line - 1 ? len : sizeof line - 1;
  memcpy(line, c, k);
  line[k] = 0;
  if(!strncmp(line, "HTTP/", 5)) {
    const char *sp = strchr(line, ' ');
    h->status = sp ? strtol(sp + 1, 0, 10) : 0;
    h->ctype[0] = 0;
    h->sent = 0;
  } else if(k > 13 && !strncasecmp(line, "Content-Type:", 13)) {
    const char *v = line + 13;
    size_t j = 0;
    while(*v == ' ' || *v == '\t') v++;
    while(*v && *v != '\r' && *v != '\n' && j + 1 < sizeof h->ctype) h->ctype[j++] = *v++;
    h->ctype[j] = 0;
  } else if(k && (line[0] == '\r' || line[0] == '\n')) {
    if(!h->sent && !((h->status >= 100 && h->status < 200) ||
                     (h->status >= 300 && h->status < 400))) {
      stream_meta(h->w, h->status, h->ctype, "");
      h->sent = 1;
    }
  }
  return len;
}

static size_t sbody(void *c, size_t s, size_t n, void *u) {
  HRESP *h = u;
  size_t len = s * n;
  if(h->sent && len) write_all(h->w, c, len);
  return len;
}

static void hcs(const char *m, const char *p, const char *body, int w) {
  CURL *c;
  struct curl_slist *h = 0;
  HRESP hs;
  CURLcode e = CURLE_FAILED_INIT;
  long sc = 0;
  char url[4096];
  memset(&hs, 0, sizeof hs);
  hs.w = w;
  curl_global_init(CURL_GLOBAL_DEFAULT);
  c = curl_easy_init();
  snprintf(url, sizeof url, "%s%s", EP, p);
  h = provider_headers("text/event-stream, application/json");
  if(c) {
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, m);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, shdr);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &hs);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sbody);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &hs);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    if(body && *body) {
      curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
      curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    }
    e = curl_easy_perform(c);
    if(e == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &sc);
  }
  if(!hs.sent) {
    char err[256] = "";
    if(e != CURLE_OK) snprintf(err, sizeof err, "%s", curl_easy_strerror(e));
    stream_meta(w, e == CURLE_OK ? (hs.status ? hs.status : sc) : 0, hs.ctype, err);
  } else if(e != CURLE_OK && strstr(hs.ctype, "event-stream")) {
    stream_error_event(w, curl_easy_strerror(e));
  }
  if(c) curl_easy_cleanup(c);
  if(h) curl_slist_free_all(h);
  curl_global_cleanup();
  close(w);
  COV_DUMP();
  _exit(0);
}

static int http_read(int fd, char **out, double dl, int *st) {
  BUF b; bg(&b);
  read_fd_until(fd, &b, dl, MAX_HTTP_BYTES, st);
  *out = b.p;
  return (int)b.n;
}

static json_object *hq_to(const char *m, const char *p, const char *body, int timeout_secs) {
  int f[2], st = 0;
  pid_t k;
  char *buf = 0;
  int n;
  json_object *r;
  if(pipe(f)) return 0;
  if((k = fork()) < 0) { close(f[0]); close(f[1]); return 0; }
  if(!k) {
    dup2(f[1], 1);
    close_extra_fds(f[0], f[1]);
    close(f[0]);
    close(f[1]);
    hc(m, p, body, 1);
    _exit(1);
  }
  close(f[1]);
  double dl = timeout_secs > 0 ? now_mono() + timeout_secs : 0;
  n = http_read(f[0], &buf, dl, &st);
  close(f[0]);
  if(st == READ_INTERRUPTED || st == READ_TIMEOUT || IN) kill(k, SIGKILL);
  waitpid_nointr(k, 0, 0);
  r = n > 0 && buf ? json_tokener_parse(buf) : 0;
  free(buf);
  if(!r || json_object_get_type(r) != json_type_object) {
    if(r) json_object_put(r);
    r = json_object_new_object();
    A(r, "status", N(599));
    A(r, "success", B(0));
    A(r, "error", S(st == READ_TIMEOUT ? "request timed out"
                      : (st == READ_INTERRUPTED || IN) ? "request interrupted"
                      : st == READ_TOO_LARGE ? "response too large" : "no response"));
    A(r, "content", S(""));
  }
  return r;
}

/* Streaming response parser states. */
typedef enum {
  STREAM_EMPTY = 0, /* no valid event parsed yet */
  STREAM_EVENTS,    /* valid events seen, still accepting them */
  STREAM_ERROR      /* invalid event or provider error: stop parsing */
} STREAM_STATE;

typedef enum {
  REASON_IDLE = 0, /* no reasoning delta yet */
  REASON_ACTIVE,   /* reasoning events emitted */
  REASON_DONE      /* reasoning closed; later reasoning is ignored */
} REASON_STATE;

typedef struct {
  BUF in_line;
  BUF event;
  BUF content;
  BUF reasoning;
  BUF reasoning_content;
  BUF model;
  json_object *tool_calls;
  json_object *usage;
  REASON_STATE reasoning_state;
  STREAM_STATE stream_state;
  int done; /* [DONE] received: ignore all later chunks */
  char error[300];
} SREAD;

static void jappend_str(json_object *o, const char *k, const char *s) {
  const char *old;
  BUF b;
  if(!o || !s || !*s) return;
  old = GS(o, k);
  if(!old || !*old) { A(o, k, S(s)); return; }
  bg(&b);
  bs(&b, old);
  bs(&b, s);
  A(o, k, S(b.p));
  bfree(&b);
}

static void sread_reasoning(SREAD *s, const char *txt) {
  if(!txt || !*txt || s->reasoning_state == REASON_DONE) return;
  s->reasoning_state = REASON_ACTIVE;
  emit_text("reasoning", txt);
}

static void sread_reasoning_end(SREAD *s) {
  if(s->reasoning_state == REASON_DONE) return;
  if(s->reasoning_state == REASON_ACTIVE) emit_type("reasoning_end");
  s->reasoning_state = REASON_DONE;
}

static void sread_content(SREAD *s, const char *txt) {
  if(!txt || !*txt) return;
  sread_reasoning_end(s);
  emit_text("text_delta", txt);
  bs(&s->content, txt);
}

static void sread_tool_calls(SREAD *s, json_object *tcs) {
  if(!tcs || json_object_get_type(tcs) != json_type_array) return;
  sread_reasoning_end(s);
  if(!s->tool_calls) s->tool_calls = json_object_new_array();
  for(size_t i = 0; i < json_object_array_length(tcs); i++) {
    json_object *item = json_object_array_get_idx(tcs, (int)i);
    int idx;
    json_object *t, *f, *tf;
    const char *id, *ty;
    if(!item || json_object_get_type(item) != json_type_object) continue;
    idx = GN(item, "index", (int)i);
    if(idx < 0) idx = (int)i;
    while((int)json_object_array_length(s->tool_calls) <= idx) {
      json_object *ph = json_object_new_object();
      A(ph, "id", S(""));
      A(ph, "type", S("function"));
      A(ph, "function", json_object_new_object());
      json_object_array_add(s->tool_calls, ph);
    }
    t = json_object_array_get_idx(s->tool_calls, idx);
    id = GS(item, "id");
    if(id && *id) A(t, "id", S(id));
    ty = GS(item, "type");
    if(ty && *ty) A(t, "type", S(ty));
    f = G(item, "function");
    if(f && json_object_get_type(f) == json_type_object) {
      tf = G(t, "function");
      jappend_str(tf, "name", GS(f, "name"));
      jappend_str(tf, "arguments", GS(f, "arguments"));
    }
  }
}

static void sread_dispatch(SREAD *s) {
  char *data = s->event.p;
  size_t n = s->event.n;
  json_object *o, *err, *choices, *ch, *delta;
  const char *md;
  if(!n) return;
  while(n && (data[n - 1] == '\r' || data[n - 1] == '\n' ||
              data[n - 1] == ' ' || data[n - 1] == '\t')) data[--n] = 0;
  s->event.n = 0;
  if(!data[0] || s->done || s->stream_state == STREAM_ERROR) return;
  if(!strcmp(data, "[DONE]")) { s->done = 1; return; }
  o = json_tokener_parse(data);
  data[0] = 0;
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    if(s->stream_state == STREAM_EMPTY) {
      snprintf(s->error, sizeof s->error, "invalid streaming event");
      s->stream_state = STREAM_ERROR;
    }
    return;
  }
  err = G(o, "error");
  if(err && json_object_get_type(err) != json_type_null) {
    const char *msg = GS(err, "message");
    if(!msg && json_object_get_type(err) == json_type_string) msg = json_object_get_string(err);
    snprintf(s->error, sizeof s->error, "%s", msg ? msg : "stream error");
    s->stream_state = STREAM_ERROR;
    json_object_put(o);
    return;
  }
  s->stream_state = STREAM_EVENTS;
  md = GS(o, "model");
  if(md && *md) { s->model.n = 0; if(s->model.p) s->model.p[0] = 0; bs(&s->model, md); }
  err = G(o, "usage");
  if(err && json_object_get_type(err) == json_type_object) {
    if(s->usage) json_object_put(s->usage);
    s->usage = json_object_get(err);
  }
  choices = G(o, "choices");
  if(choices && json_object_get_type(choices) == json_type_array && json_object_array_length(choices)) {
    ch = json_object_array_get_idx(choices, 0);
    delta = ch && json_object_get_type(ch) == json_type_object ? G(ch, "delta") : 0;
    if(delta && json_object_get_type(delta) == json_type_object) {
      const char *rc = GS(delta, "reasoning_content");
      const char *rr = GS(delta, "reasoning");
      const char *co = GS(delta, "content");
      json_object *tcs = G(delta, "tool_calls");
      if(s->reasoning_state != REASON_DONE) {
        if(rc && *rc) { bs(&s->reasoning_content, rc); sread_reasoning(s, rc); }
        if(rr && *rr) {
          bs(&s->reasoning, rr);
          if(!(rc && *rc)) sread_reasoning(s, rr);
        }
      }
      if(co && *co) sread_content(s, co);
      if(tcs && json_object_get_type(tcs) == json_type_array) sread_tool_calls(s, tcs);
    }
  }
  json_object_put(o);
}

static void sread_line(SREAD *s) {
  char *line = s->in_line.p;
  if(s->in_line.n && line[s->in_line.n - 1] == '\r') {
    s->in_line.n--;
    line[s->in_line.n] = 0;
  }
  if(!s->in_line.n) {
    sread_dispatch(s);
    return;
  }
  if(!strncmp(line, "data:", 5)) {
    const char *v = line + 5;
    if(*v == ' ') v++;
    if(s->event.n) bs(&s->event, "\n");
    bs(&s->event, v);
  }
  s->in_line.n = 0;
  if(line) line[0] = 0;
}

static void sread_feed(SREAD *s, const char *buf, size_t n) {
  size_t i = 0;
  while(i < n) {
    const char *nl = memchr(buf + i, '\n', n - i);
    if(!nl) { ba(&s->in_line, buf + i, n - i); break; }
    ba(&s->in_line, buf + i, (size_t)(nl - (buf + i)));
    sread_line(s);
    i = (size_t)(nl - buf) + 1;
  }
}

static void sread_finish_output(SREAD *s) {
  sread_reasoning_end(s);
  if(s->content.n) emit_type("text_end");
}

static json_object *sread_response(SREAD *s) {
  json_object *m = json_object_new_object();
  json_object *choices = json_object_new_array();
  json_object *ch = json_object_new_object();
  json_object *p = json_object_new_object();
  A(m, "role", S("assistant"));
  if(s->reasoning.n) A(m, "reasoning", S(s->reasoning.p));
  if(s->reasoning_content.n) A(m, "reasoning_content", S(s->reasoning_content.p));
  if(s->content.n) A(m, "content", S(s->content.p));
  if(s->tool_calls) {
    json_object *clean = json_object_new_array();
    for(size_t i = 0; i < json_object_array_length(s->tool_calls); i++) {
      json_object *t = json_object_array_get_idx(s->tool_calls, (int)i);
      json_object *f;
      const char *id, *name, *args;
      if(!t || json_object_get_type(t) != json_type_object) continue;
      f = G(t, "function");
      id = GS(t, "id");
      name = f ? GS(f, "name") : 0;
      args = f ? GS(f, "arguments") : 0;
      if((!id || !*id) && (!name || !*name) && (!args || !*args)) continue;
      json_object_array_add(clean, json_object_get(t));
    }
    if(json_object_array_length(clean)) A(m, "tool_calls", clean);
    else json_object_put(clean);
  }
  A(ch, "index", N(0));
  A(ch, "message", m);
  A(ch, "finish_reason", S("stop"));
  json_object_array_add(choices, ch);
  A(p, "choices", choices);
  if(s->model.n) A(p, "model", S(s->model.p));
  else if(MOD && *MOD) A(p, "model", S(MOD));
  if(s->usage) A(p, "usage", json_object_get(s->usage));
  return p;
}

static void sread_free(SREAD *s) {
  bfree(&s->in_line);
  bfree(&s->event);
  bfree(&s->content);
  bfree(&s->reasoning);
  bfree(&s->reasoning_content);
  bfree(&s->model);
  if(s->tool_calls) json_object_put(s->tool_calls);
  if(s->usage) json_object_put(s->usage);
}

typedef enum {
  HDR_WAIT = 0, /* waiting for the response header line */
  HDR_SSE,      /* header accepted: body is an SSE stream */
  HDR_JSON,     /* header accepted: body is a plain JSON response */
  HDR_BAD       /* header line invalid: fail without guessing */
} HDR_STATE;

json_object *hq_chat(const char *body, int *live) {
  int f[2], st = 0, eof = 0, status = 0, success = 0;
  HDR_STATE hstate = HDR_WAIT;
  pid_t k;
  BUF pend, rawbody;
  SREAD sr;
  json_object *hdr = 0, *d = 0;
  const char *ctype = "", *herr;
  *live = 0;
  bg(&pend);
  bg(&rawbody);
  memset(&sr, 0, sizeof sr);
  if(pipe(f)) return 0;
  if((k = fork()) < 0) { close(f[0]); close(f[1]); return 0; }
  if(!k) {
    dup2(f[1], 1);
    close_extra_fds(f[0], f[1]);
    close(f[0]);
    close(f[1]);
    hcs("POST", "/chat/completions", body, 1);
    _exit(1);
  }
  close(f[1]);
  size_t got = 0;
  const char *cap_err = 0;
  while(!eof && !IN && !cap_err) {
    fd_set fs;
    struct timeval tv = { 0, 100000 };
    int r;
    FD_ZERO(&fs);
    FD_SET(f[0], &fs);
    r = select(f[0] + 1, &fs, 0, 0, &tv);
    if(r > 0 && FD_ISSET(f[0], &fs)) {
      char tmp[65536];
      ssize_t n = read(f[0], tmp, sizeof tmp);
      if(n > 0) {
        got += (size_t)n;
        if(got > MAX_HTTP_BYTES) cap_err = "response too large";
        else ba(&pend, tmp, (size_t)n);
      } else eof = 1;
    } else if(r < 0 && errno != EINTR) eof = 1;
    if(hstate == HDR_WAIT) {
      char *nl = pend.n ? memchr(pend.p, '\n', pend.n) : 0;
      if(nl) {
        size_t linelen = (size_t)(nl - pend.p);
        size_t consumed = linelen + 1;
        char *line = xstrndup(pend.p, linelen);
        hdr = json_tokener_parse(line);
        free(line);
        memmove(pend.p, pend.p + consumed, pend.n - consumed);
        pend.n -= consumed;
        pend.p[pend.n] = 0;
        if(hdr && json_object_get_type(hdr) == json_type_object) {
          status = GN(hdr, "status", 0);
          ctype = GS(hdr, "content_type");
          if(!ctype) ctype = "";
          success = status >= 200 && status < 300;
          if(success && strstr(ctype, "event-stream")) {
            hstate = HDR_SSE;
            *live = 1;
            emit_type("stream_start");
          } else hstate = HDR_JSON;
        } else {
          if(hdr) json_object_put(hdr);
          hdr = 0;
          hstate = HDR_BAD;
        }
      }
    }
    if((hstate == HDR_SSE || hstate == HDR_JSON) && pend.n) {
      if(hstate == HDR_SSE) sread_feed(&sr, pend.p, pend.n);
      else ba(&rawbody, pend.p, pend.n);
      pend.n = 0;
      pend.p[0] = 0;
    }
  }
  if(IN) st = 1;
  close(f[0]);
  if(st == 1 || IN || cap_err) kill(k, SIGKILL);
  waitpid_nointr(k, 0, 0);
  bfree(&pend);
  if(hstate == HDR_SSE) {
    if(!st && eof) {
      if(sr.in_line.n) sread_line(&sr);
      if(sr.event.n) sread_dispatch(&sr);
    }
    sread_finish_output(&sr);
  }
  d = json_object_new_object();
  if(st == 1 || IN) {
    A(d, "status", N(599));
    A(d, "success", B(0));
    A(d, "error", S("request interrupted"));
    A(d, "content", S(""));
  } else if(cap_err) {
    A(d, "status", N(599));
    A(d, "success", B(0));
    A(d, "error", S(cap_err));
    A(d, "content", S(""));
  } else if(!hdr || json_object_get_type(hdr) != json_type_object) {
    A(d, "status", N(599));
    A(d, "success", B(0));
    A(d, "error", S("no response"));
    A(d, "content", S(""));
  } else {
    herr = GS(hdr, "error");
    if(!status && herr && *herr) status = 599;
    A(d, "status", N(status));
    if(hstate == HDR_SSE) {
      if(sr.stream_state == STREAM_ERROR) {
        A(d, "success", B(0));
        A(d, "error", S(sr.error[0] ? sr.error : "stream error"));
        A(d, "content", S(""));
      } else if(sr.stream_state == STREAM_EVENTS) {
        A(d, "success", B(1));
        A(d, "content", S(""));
        A(d, "parsed", sread_response(&sr));
      } else {
        A(d, "success", B(1));
        A(d, "content", S(""));
      }
    } else {
      A(d, "success", B(success));
      A(d, "content", S(rawbody.p ? rawbody.p : ""));
      if(herr && *herr && !success) A(d, "error", S(herr));
    }
  }
  sread_free(&sr);
  bfree(&rawbody);
  if(hdr) json_object_put(hdr);
  return d;
}

json_object *provider_get(const char *path) { return hq_to("GET", path, 0, 10); }
const char *provider_model_id(void) { return MOD; }
const char *provider_endpoint(void) { return EP; }

/* Emits a provider_error event for a failed request. Returns 1 on success. */
int provider_check(json_object *r, const char *method, const char *path) {
  const char *err, *body;
  char head[64];
  int st;
  if(r && GB(r, "success", 0)) return 1;
  st = r ? GN(r, "status", 0) : 0;
  err = r ? GS(r, "error") : 0;
  body = r ? GS(r, "content") : 0;
  if(err && *err) provider_error_msg(method, path, err, body);
  else if(st >= 200 && st < 300) provider_error_msg(method, path, "invalid response", body);
  else if(st) {
    snprintf(head, sizeof head, "HTTP %d", st);
    provider_error_msg(method, path, head, body);
  } else provider_error_msg(method, path, "no response", body);
  return 0;
}

static json_object *copy_message_without_images(json_object *m) {
  if(!m || json_object_get_type(m) != json_type_object) return json_object_get(m);
  json_object *out = json_object_new_object();
  json_object_object_foreach(m, k, v) {
    if(strcmp(k, "images") != 0) A(out, k, json_object_get(v));
  }
  return out;
}

/* Tool messages stay text-only; queued images follow after the tool block as a
   user message, matching pi's OpenAI-compatible image tool result handling. */
static void flush_image_attachments(json_object *out, json_object **pending) {
  if(!pending || !*pending) return;
  json_object *imgs = *pending;
  *pending = 0;
  json_object *content = json_object_new_array();
  json_object *tp = json_object_new_object();
  A(tp, "type", S("text"));
  A(tp, "text", S("Attached image(s) from tool result:"));
  json_object_array_add(content, tp);
  for(size_t i = 0; i < json_object_array_length(imgs); i++) {
    json_object *im = json_object_array_get_idx(imgs, (int)i);
    const char *mime = im ? GS(im, "mime_type") : 0;
    const char *data = im ? GS(im, "data") : 0;
    if(!mime || !*mime || !data) continue;
    BUF u; bg(&u);
    bf(&u, "data:%s;base64,%s", mime, data);
    json_object *part = json_object_new_object();
    A(part, "type", S("image_url"));
    json_object *iu = json_object_new_object();
    A(iu, "url", S(u.p ? u.p : ""));
    A(part, "image_url", iu);
    bfree(&u);
    json_object_array_add(content, part);
  }
  if(json_object_array_length(content) > 1) {
    json_object *um = json_object_new_object();
    A(um, "role", S("user"));
    A(um, "content", content);
    json_object_array_add(out, um);
  } else json_object_put(content);
  json_object_put(imgs);
}

/* User turns with attached images become OpenAI-style content parts. */
static json_object *user_message_with_images(json_object *m, json_object *imgs) {
  json_object *out = json_object_new_object();
  A(out, "role", S("user"));
  json_object *content = json_object_new_array();
  const char *text = GS(m, "content");
  if(text && *text) {
    json_object *tp = json_object_new_object();
    A(tp, "type", S("text"));
    A(tp, "text", S(text));
    json_object_array_add(content, tp);
  }
  for(size_t i = 0; i < json_object_array_length(imgs); i++) {
    json_object *im = json_object_array_get_idx(imgs, (int)i);
    const char *mime = im ? GS(im, "mime_type") : 0;
    const char *data = im ? GS(im, "data") : 0;
    if(!mime || !*mime || !data) continue;
    BUF u; bg(&u);
    bf(&u, "data:%s;base64,%s", mime, data);
    json_object *part = json_object_new_object();
    A(part, "type", S("image_url"));
    json_object *iu = json_object_new_object();
    A(iu, "url", S(u.p ? u.p : ""));
    A(part, "image_url", iu);
    bfree(&u);
    json_object_array_add(content, part);
  }
  A(out, "content", content);
  return out;
}

static json_object *request_messages_with_images(json_object *ms) {
  if(!ms || json_object_get_type(ms) != json_type_array) return 0;
  json_object *out = json_object_new_array();
  json_object *pending = 0;
  for(size_t i = 0; i < json_object_array_length(ms); i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    const char *role = m && json_object_get_type(m) == json_type_object ? GS(m, "role") : 0;
    json_object *imgs = m && json_object_get_type(m) == json_type_object ? G(m, "images") : 0;
    int is_tool = role && !strcmp(role, "tool");
    int has_imgs = imgs && json_object_get_type(imgs) == json_type_array &&
                   json_object_array_length(imgs) > 0;
    if(is_tool && has_imgs) {
      json_object_array_add(out, copy_message_without_images(m));
      if(!pending) pending = json_object_new_array();
      for(size_t j = 0; j < json_object_array_length(imgs); j++)
        json_object_array_add(pending, json_object_get(json_object_array_get_idx(imgs, (int)j)));
    } else if(has_imgs && role && !strcmp(role, "user")) {
      flush_image_attachments(out, &pending);
      json_object_array_add(out, user_message_with_images(m, imgs));
    } else {
      flush_image_attachments(out, &pending);
      json_object_array_add(out, copy_message_without_images(m));
    }
  }
  flush_image_attachments(out, &pending);
  return out;
}

char *request_body(void) {
  json_object *req = json_object_new_object();
  if(SSN) {
    json_object_object_foreach(SSN, k, v) {
      if(!strcmp(k, "codemode_store") || !strcmp(k, "compaction") ||
         !strcmp(k, "session_id") || !strcmp(k, "name") || !strcmp(k, "usage")) continue;
      json_object_object_add(req, k, json_object_get(v));
    }
  }
  json_object *pm = tuck_request_messages();
  json_object *msgs = pm ? pm : (SSN ? G(SSN, "messages") : 0);
  json_object *outmsgs = request_messages_with_images(msgs);
  if(outmsgs) A(req, "messages", outmsgs);
  if(pm) json_object_put(pm);
  A(req, "stream", B(STREAM));
  if(STREAM) {
    json_object *so = json_object_new_object();
    A(so, "include_usage", B(1));
    A(req, "stream_options", so);
  }
  const char *s = json_object_to_json_string_ext(req, JSON_C_TO_STRING_PLAIN);
  char *body = xstrdup(s ? s : "{}");
  json_object_put(req);
  return body;
}
