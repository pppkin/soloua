/*
  Soloua: a minimal coding agent with a LuaJIT codemode.
  Based on the design of Solo-C (public domain) and pi's codemode philosophy.
*/
#include "soloua.h"
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <curl/curl.h>
#include <readline/readline.h>
#include <readline/history.h>

/* Globals shared with util.c / tools.c / codemode.c */
char *TMP = 0;
int TO = 120;
int CLR = 1;
volatile sig_atomic_t IN = 0;
json_object *SSN = 0;
char SH[256] = "/bin/sh";

static char *EP = 0, *KEY = 0, *MOD = 0, *RSN = 0, *SF = 0, *SYS = 0, *SELF = 0;
static int QUIT = 0;
static double TEMP = 0.7;

#define ER (CLR ? "\r\e[K" : "")
#define DIM "\e[2m"
#define GRY "\e[90m"
#define YEL "\e[33m"
#define BLD "\e[1;37m"
#define OF "\e[0m"

static void onint(int s) { (void)s; IN = 1; }
static int ci_hook(void) {
  if(IN) { rl_replace_line("", 1); rl_redisplay(); }
  return 0;
}

static void setstr(char **slot, const char *v) { free(*slot); *slot = xstrdup(v); }
static void rtrim(char *s) { size_t n = strlen(s); while(n && isspace((unsigned char)s[n - 1])) s[--n] = 0; }

/* ------------------------------------------------------------------------- */
/* HTTP provider shim (OpenAI-compatible /chat/completions and /models)      */

static size_t wcb(void *c, size_t s, size_t n, void *u) { ba((BUF *)u, c, s * n); return s * n; }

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
  h = curl_slist_append(h, "Content-Type: application/json");
  h = curl_slist_append(h, "Accept: application/json");
  if(KEY && *KEY) {
    char a[4096];
    snprintf(a, sizeof a, "Authorization: Bearer %s", KEY);
    h = curl_slist_append(h, a);
  }
  if(c) {
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, m);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, wcb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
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
  j = json_object_to_json_string_ext(r, JSON_C_TO_STRING_PLAIN);
  {
    size_t l = strlen(j), o = 0;
    while(o < l) {
      ssize_t n = write(w, j + o, l - o);
      if(n > 0) o += (size_t)n;
      else if(n < 0 && errno == EINTR) continue;
      else break;
    }
  }
  free(b.p);
  json_object_put(r);
  if(c) curl_easy_cleanup(c);
  if(h) curl_slist_free_all(h);
  curl_global_cleanup();
  _exit(0);
}

static int http_read(int fd, char **out, double dl, int *st) {
  BUF b; bg(&b);
  char buf[65536];
  *st = 0;
  for(;;) {
    if(IN) { *st = 1; break; }
    if(dl > 0 && now_mono() >= dl) { *st = 2; break; }
    fd_set fs; FD_ZERO(&fs); FD_SET(fd, &fs);
    struct timeval tv = { 0, 100000 };
    int r = select(fd + 1, &fs, 0, 0, &tv);
    if(r > 0 && FD_ISSET(fd, &fs)) {
      ssize_t n = read(fd, buf, sizeof buf);
      if(n <= 0) break;
      ba(&b, buf, (size_t)n);
    } else if(r < 0 && errno != EINTR) break;
  }
  *out = b.p;
  return (int)b.n;
}

static json_object *hq(const char *m, const char *p, const char *body) {
  int f[2], st = 0;
  pid_t k;
  char *buf = 0;
  int n;
  json_object *r;
  if(pipe(f)) return 0;
  if((k = fork()) < 0) { close(f[0]); close(f[1]); return 0; }
  if(!k) {
    close(f[0]);
    dup2(f[1], 1);
    close(f[1]);
    hc(m, p, body, 1);
    _exit(1);
  }
  close(f[1]);
  n = http_read(f[0], &buf, 0, &st);
  close(f[0]);
  if(st == 1 || IN) kill(k, SIGKILL);
  waitpid(k, 0, 0);
  r = n > 0 && buf ? json_tokener_parse(buf) : 0;
  free(buf);
  if(!r || json_object_get_type(r) != json_type_object) {
    if(r) json_object_put(r);
    r = json_object_new_object();
    A(r, "content", S(""));
  }
  return r;
}

static char *request_body(void) {
  json_object *req = json_object_new_object();
  if(SSN) {
    json_object_object_foreach(SSN, k, v) {
      if(!strcmp(k, "codemode_store") || !strcmp(k, "custom_tools")) continue;
      json_object_object_add(req, k, json_object_get(v));
    }
  }
  const char *s = json_object_to_json_string_ext(req, JSON_C_TO_STRING_PLAIN);
  char *body = xstrdup(s ? s : "{}");
  json_object_put(req);
  return body;
}

/* ------------------------------------------------------------------------- */
/* Session                                                                   */

void session_save(void) {
  FILE *f;
  const char *j;
  if(!SSN || !SF || !(f = fopen(SF, "w"))) return;
  j = json_object_to_json_string_ext(SSN, JSON_C_TO_STRING_PRETTY);
  if(j) fputs(j, f);
  fclose(f);
}

static void session_load(void) {
  FILE *f = fopen(SF, "r");
  long n;
  char *b;
  json_object *o, *m;
  if(!f) return;
  fseek(f, 0, SEEK_END);
  n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if(n < 1) { fclose(f); return; }
  b = malloc((size_t)n + 1);
  if(!b) { fclose(f); return; }
  size_t got = fread(b, 1, (size_t)n, f);
  b[got] = 0;
  fclose(f);
  o = json_tokener_parse(b);
  free(b);
  m = o ? G(o, "messages") : 0;
  if(!m || json_object_get_type(m) != json_type_array) {
    if(o) json_object_put(o);
    return;
  }
  if(SSN) json_object_put(SSN);
  SSN = o;
}

static char *build_system_prompt(void) {
  if(SYS && *SYS) return xstrdup(SYS);
  BUF b; bg(&b);
  bf(&b,
    "You are Soloua, a minimal but capable coding agent. Solve the user's task with the tools provided: "
    "read, write, edit, bash, grep, find, ls, define_tool, codemode, plus any custom tools you define.\n"
    "Work fast. Never fabricate results: report only what your tools actually returned. Inspect, build and verify concretely. "
    "On failure read the error and retry with a fix; never repeat the same failing action. Avoid context overflow: check file length before reading, and filter large outputs inside codemode. "
    "Stop when the goal is met; report results, not process.\n"
    "Prefer read/write/edit/grep/find/ls over shell equivalents for file work; use bash for commands, builds and tests.\n"
    "Use define_tool to grow your toolkit: turn a repeatable workflow into a custom LuaJIT tool. It persists in the session and becomes a normal tool in your tool list and in codemode's `tools.*`. Custom tools receive their arguments in global `args` and can call `tools.*`, `text()`, `return`, `print`/`console.*`, `api()`; they cannot call codemode or use store/load.\n"
    "Use codemode (LuaJIT) to batch tool calls, chain them, or filter large output instead of many separate tool calls. "
    "Scripts call `tools.<name>(args)` with one Lua table per call, synchronously, and only what they emit with `text()`, `return`, or `print`/`console.*` reaches you. "
    "`return api(\"...\")` shows tool declarations; `tools.bash(args)` resolves to a table with `output`, `truncated`, `full_output_path?`, `full_output_error?`, `exit_code`, `wall_time_seconds`, while the other tools resolve to text strings.\n"
    "Use `%s` (create it if missing) for all scratch files: logs, downloads, temp builds. "
    "Put permanent artifacts in the current working directory unless told otherwise. Write files with the write tool, not shell redirection, unless you need shell features.\n"
    "A multi-stage task can be split into subagents: copy the current session file `.soloua_sess.json` into a fresh directory under `%s`, "
    "work from there and run `SOLOUA_ENDPOINT=%s %s 'the subtask, stated in full'`. "
    "The copy carries the model, tools and system prompt, so a subagent starts from this same setup and appends its own turns to that file only: its answer, progress and token stats arrive on stdout while the banner goes to stderr, so launch independent subtasks in parallel with `&` and keep their tool output out of your context. "
    "Put SOLOUA_MODEL, SOLOUA_REASON or SOLOUA_TEMP in front of SOLOUA_ENDPOINT to give a subagent a different setup.\n"
    "When writing code: two-space indent, no tabs (Makefiles excepted); no space between a keyword and `(` in C-like languages; fewest third-party dependencies; always test; no emojis; respect AGENTS.md.\n"
    "Reply in concise, human-formatted plain text, not Markdown.\n"
    "\n## codemode\n"
    "LuaJIT scripts can call every tool in your tool list except `codemode` through `tools.<name>(args)` (including `define_tool` and custom tools).\n"
    "Globals: `text(value)`, `print(...)`, `console.log/info/warn/error/debug(...)`, `exit()`, `store(key, value)`/`load(key)` across calls, `api(...)`, `ALL_TOOLS`, `searchTools(query, opts)`, `describeTool(name)`, `describeNamespace(name)`.\n"
    "Optional first line: `-- @options: {\"max_output_tokens\": 10000, \"timeout_ms\": 60000}`. The timeout is a hard deadline enforced by killing the forked LuaJIT worker; omit it for no deadline (Ctrl-C still interrupts). The sandbox has no io, os, package, require, debug, ffi or jit.",
    TMP ? TMP : "/tmp/soloua", TMP ? TMP : "/tmp/soloua", EP ? EP : "", SELF ? SELF : "soloua");
  return b.p ? b.p : xstrdup("You are Soloua.");
}

static json_object *make_system_message(void) {
  char *sp = build_system_prompt();
  json_object *sy = json_object_new_object();
  A(sy, "role", S("system"));
  A(sy, "content", S(sp));
  free(sp);
  return sy;
}

static void create_session(void) {
  json_object *ms;
  if(SSN) json_object_put(SSN);
  SSN = json_object_new_object();
  A(SSN, "model", S(MOD));
  A(SSN, "reasoning_effort", S(RSN));
  A(SSN, "temperature", D(TEMP));
  A(SSN, "stream", B(0));
  A(SSN, "tool_choice", S("auto"));
  A(SSN, "tools", tool_build_schema());
  A(SSN, "codemode_store", json_object_new_object());
  A(SSN, "custom_tools", json_object_new_array());
  ms = json_object_new_array();
  json_object_array_add(ms, make_system_message());
  A(SSN, "messages", ms);
}

static void refresh_system_message(void) {
  json_object *ms = G(SSN, "messages");
  if(!ms || json_object_get_type(ms) != json_type_array) return;
  if(json_object_array_length(ms) > 0) {
    json_object *first = json_object_array_get_idx(ms, 0);
    if(first && json_object_get_type(first) == json_type_object && GS(first, "role") && !strcmp(GS(first, "role"), "system")) {
      char *sp = build_system_prompt();
      A(first, "content", S(sp));
      free(sp);
      return;
    }
  }
  /* No system message at the front: prepend one. */
  json_object *nm = json_object_new_array();
  json_object_array_add(nm, make_system_message());
  for(size_t i = 0; i < json_object_array_length(ms); i++)
    json_object_array_add(nm, json_object_get(json_object_array_get_idx(ms, (int)i)));
  A(SSN, "messages", nm);
}

void session_tools_changed(void) {
  if(!SSN) return;
  A(SSN, "tools", tool_build_schema());
  refresh_system_message();
  session_save();
}

static void sync_globals_from_session(void) {
  const char *s;
  if(!SSN) return;
  if((s = GS(SSN, "model")) && *s) setstr(&MOD, s);
  if((s = GS(SSN, "reasoning_effort")) && *s) setstr(&RSN, s);
  if(G(SSN, "temperature")) TEMP = GD(SSN, "temperature", TEMP);
}

/* ------------------------------------------------------------------------- */
/* Tool calls in the agent loop                                              */

static int execute_tool_calls(json_object *tc, int *ran_out) {
  int ran = 0;
  json_object *ms = G(SSN, "messages");
  if(!tc || json_object_get_type(tc) != json_type_array) { *ran_out = 0; return 0; }
  for(size_t i = 0; i < json_object_array_length(tc); i++) {
    json_object *item = json_object_array_get_idx(tc, (int)i);
    json_object *fn = item && json_object_get_type(item) == json_type_object ? G(item, "function") : 0;
    const char *id = item && json_object_get_type(item) == json_type_object ? GS(item, "id") : 0;
    const char *name = fn && json_object_get_type(fn) == json_type_object ? GS(fn, "name") : 0;
    json_object *args = 0;
    char *argerr = 0;
    if(!fn || json_object_get_type(fn) != json_type_object || !name || !*name) {
      argerr = xstrdup("error: this tool call carried no usable function name, so nothing ran.");
    } else {
      json_object *av = G(fn, "arguments");
      if(av && json_object_get_type(av) == json_type_string) {
        const char *s = json_object_get_string(av);
        const char *q = s;
        while(*q && isspace((unsigned char)*q)) q++;
        if(!*q) {
          argerr = xstrdup("error: this tool call carried no arguments JSON object, so nothing ran.");
        } else {
          json_object *parsed = json_tokener_parse(s);
          if(!parsed || json_object_get_type(parsed) != json_type_object) {
            if(parsed) json_object_put(parsed);
            BUF e; bg(&e);
            bf(&e, "error: arguments for tool %s are not a valid JSON object, so nothing ran.", name);
            argerr = e.p;
          } else args = parsed;
        }
      } else if(av && json_object_get_type(av) == json_type_object) {
        args = json_object_get(av);
      } else {
        argerr = xstrdup("error: this tool call carried no arguments JSON object, so nothing ran.");
      }
    }
    char *out_text = 0;
    TOOLRES res;
    memset(&res, 0, sizeof res);
    if(argerr) {
      out_text = xstrdup(argerr);
      free(argerr);
    } else {
      /* Display one compact line for the user. */
      if(!strcmp(name, "bash")) {
        const char *cmd = GS(args, "command");
        if(cmd) {
          char prev[300];
          snprintf(prev, sizeof prev, "%s", cmd);
          for(char *p = prev; *p; p++) if(*p == '\n' || *p == '\r') *p = ' ';
          printf("%s--- tool %s: $ %s%s\n", CLR ? YEL : "", id ? id : "", prev, CLR ? OF : "");
        } else printf("%s--- tool %s: bash%s\n", CLR ? YEL : "", id ? id : "", CLR ? OF : "");
      } else if(!strcmp(name, "codemode")) {
        const char *code = GS(args, "code");
        printf("%s--- tool %s: codemode (%zu chars Lua)%s\n", CLR ? YEL : "", id ? id : "", code ? strlen(code) : 0, CLR ? OF : "");
      } else {
        json_object *clone = json_object_get(args);
        const char *js = clone ? json_object_to_json_string_ext(clone, JSON_C_TO_STRING_PLAIN) : "";
        char prev[300];
        snprintf(prev, sizeof prev, "%.260s", js ? js : "");
        printf("%s--- tool %s: %s %s%s\n", CLR ? YEL : "", id ? id : "", name, prev, CLR ? OF : "");
        if(clone) json_object_put(clone);
      }
      fflush(stdout);
      tool_execute(name, args, &res, 0, 0);
      if(res.dispatched) ran++;
      out_text = xstrdup(res.text ? res.text : "");
      if(res.is_error) {
        char prev[300];
        snprintf(prev, sizeof prev, "%.260s", out_text);
        for(char *p = prev; *p; p++) if(*p == '\n' || *p == '\r') *p = ' ';
        printf("%s--- tool %s error: %s%s\n", CLR ? GRY : "", id ? id : "", prev, CLR ? OF : "");
        fflush(stdout);
      }
      toolres_free(&res);
    }
    if(args) json_object_put(args);
    if(ms) {
      json_object *tm = json_object_new_object();
      A(tm, "role", S("tool"));
      A(tm, "tool_call_id", S(id ? id : ""));
      A(tm, "content", S(out_text ? out_text : ""));
      json_object_array_add(ms, tm);
      session_save();
    }
    free(out_text);
    if(IN) { IN = 0; puts("interrupted"); *ran_out = ran; return 130; }
  }
  *ran_out = ran;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Agent loop                                                                */

static int ask(const char *in) {
  json_object *ms, *d, *p, *ch, *m, *as, *tc, *u;
  const char *raw, *co, *rs, *rc2, *mn;
  int dead_rounds = 0;
  if(!(ms = G(SSN, "messages"))) return 1;
  as = json_object_new_object();
  A(as, "role", S("user"));
  A(as, "content", S(in));
  json_object_array_add(ms, as);
  session_save();
  for(;;) {
    IN = 0;
    printf("%s%s...requesting...%s", CLR ? BLD : "", CLR ? GRY : "", CLR ? OF : "");
    fflush(stdout);
    char *body = request_body();
    d = hq("POST", "/chat/completions", body);
    free(body);
    raw = d ? GS(d, "content") : 0;
    p = raw ? json_tokener_parse(raw) : 0;
    m = 0;
    ch = p ? G(p, "choices") : 0;
    if(ch && json_object_get_type(ch) == json_type_array && json_object_array_length(ch))
      m = G(json_object_array_get_idx(ch, 0), "message");
    printf("%s", ER);
    fflush(stdout);
    if(IN) {
      puts("interrupted");
      if(p) json_object_put(p);
      if(d) json_object_put(d);
      return 130;
    }
    if(!p || json_object_get_type(p) != json_type_object || !m || json_object_get_type(m) != json_type_object) {
      puts("request failed");
      if(raw && *raw) printf("%s\n", raw);
      if(p) json_object_put(p);
      if(d) json_object_put(d);
      return 1;
    }
    rs = GS(m, "reasoning");
    if(!rs) rs = GS(m, "reasoning_content");
    if(rs && *rs)
      printf("\n%s--- reasoning start ---%s\n%s%s%s\n%s--- reasoning end ---%s\n\n",
             CLR ? GRY : "", CLR ? OF : "", CLR ? GRY : "", rs, CLR ? OF : "", CLR ? GRY : "", CLR ? OF : "");
    co = GS(m, "content");
    if(co && *co) {
      printf("%s", co);
      if(co[strlen(co) - 1] != '\n') puts("");
    }
    tc = G(m, "tool_calls");
    as = json_object_new_object();
    A(as, "role", S("assistant"));
    if(co) A(as, "content", S(co));
    if(rs) A(as, "reasoning", S(rs));
    if((rc2 = GS(m, "reasoning_content"))) A(as, "reasoning_content", S(rc2));
    if(tc && json_object_get_type(tc) == json_type_array) A(as, "tool_calls", json_object_get(tc));
    if(ms) json_object_array_add(ms, as);
    session_save();
    if(tc && json_object_get_type(tc) == json_type_array && json_object_array_length(tc) > 0) {
      int ran = 0;
      int r = execute_tool_calls(tc, &ran);
      if(p) json_object_put(p);
      if(d) json_object_put(d);
      if(r) return r;
      if(ran > 0) dead_rounds = 0;
      else if(++dead_rounds >= 3) {
        puts("no valid tool call in three consecutive rounds, stopping the turn");
        return 1;
      }
      continue;
    }
    u = G(p, "usage");
    mn = GS(p, "model");
    if(u && json_object_get_type(u) == json_type_object)
      printf("%s--- [%s] tokens: %d (prompt %d, completion %d)%s\n", CLR ? GRY : "", mn ? mn : "?",
             GN(u, "total_tokens", 0), GN(u, "prompt_tokens", 0), GN(u, "completion_tokens", 0), CLR ? OF : "");
    else printf("%s--- [%s]%s\n", CLR ? GRY : "", mn ? mn : "?", CLR ? OF : "");
    fflush(stdout);
    if(p) json_object_put(p);
    if(d) json_object_put(d);
    return 0;
  }
}

/* ------------------------------------------------------------------------- */
/* REPL commands                                                             */

static const char *HELP =
  "Commands:\n  /help                this text\n  /quit                exit\n"
  "  /clear               reset the conversation and store, keep system prompt and custom tools\n"
  "  /models              list models available at the endpoint\n"
  "  /api_key [key|null]  show or set the key (null clears it)\n"
  "  /endpoint [url]      show or set the API endpoint\n"
  "  !cmd                 run a shell command directly, no agent\n"
  "  /name [value]        set any model parameter, e.g. /model x, /temperature 0.5,\n"
  "                       /reasoning_effort low; with no value it prints the current one\n"
  "Anything not starting with / or ! is sent to the agent as a task.\n"
  "A prompt as an argument skips the REPL: ask once, then exit, for scripts and pipes.";

static void marker_str(char *mk, size_t n, int rc, int timed_out, int interrupted) {
  if(timed_out) snprintf(mk, n, "[exit 124: still running after %ds, so it was killed]", TO);
  else if(interrupted) snprintf(mk, n, "[exit 130: interrupted, so it was killed]");
  else snprintf(mk, n, "[exit %d]", rc);
}

static int command(char *l) {
  char *k, *v;
  const char *s;
  json_object *ms, *nm;
  int rc;
  if(!strcmp(l, "/help")) { puts(HELP); return 0; }
  if(!strcmp(l, "/quit")) { QUIT = 1; return 0; }
  if(!strcmp(l, "/clear")) {
    ms = G(SSN, "messages");
    nm = json_object_new_array();
    if(ms && json_object_get_type(ms) == json_type_array && json_object_array_length(ms))
      json_object_array_add(nm, json_object_get(json_object_array_get_idx(ms, 0)));
    A(SSN, "messages", nm);
    A(SSN, "codemode_store", json_object_new_object());
    session_save();
    puts("Session cleared.");
    return 0;
  }
  if(!strcmp(l, "/models")) {
    json_object *r = hq("GET", "/models", 0);
    if(r) {
      json_object *d = 0, *arr;
      s = GS(r, "content");
      if(s) d = json_tokener_parse(s);
      arr = d ? G(d, "data") : 0;
      if(arr && json_object_get_type(arr) == json_type_array)
        for(size_t i = 0; i < json_object_array_length(arr); i++) {
          s = GS(json_object_array_get_idx(arr, (int)i), "id");
          if(s) puts(s);
        }
      if(d) json_object_put(d);
      json_object_put(r);
    }
    return 0;
  }
  if(!strncmp(l, "/api_key", 8)) {
    for(v = l + 8; *v == ' '; v++);
    if(*v && (!strcmp(v, "null") || !strcmp(v, "none") || !strcmp(v, "off") || !strcmp(v, "-"))) { free(KEY); KEY = 0; }
    else if(*v) setstr(&KEY, v);
    if(KEY) printf("api_key = set, %d chars\n", (int)strlen(KEY));
    else puts("api_key = unset");
    return 0;
  }
  if(!strncmp(l, "/endpoint", 9)) {
    for(v = l + 9; *v == ' '; v++);
    if(*v) {
      setstr(&EP, v);
      for(char *e = EP + strlen(EP); e > EP && e[-1] == '/'; e--) *e = 0;
    }
    printf("endpoint = %s\n", EP);
    return 0;
  }
  if(*l == '!') {
    for(v = l + 1; *v == ' '; v++);
    printf("%s--- $ %s%s\n", CLR ? YEL : "", v, CLR ? OF : "");
    char *out = 0;
    int timed_out = 0, interrupted = 0;
    double wall = 0;
    tool_run_shell(v, TO > 0 ? (double)TO : 0, &out, &rc, &timed_out, &wall, &interrupted);
    if(out && *out) printf("%s%s%s\n", CLR ? GRY DIM : "", out, CLR ? OF : "");
    char mk[96];
    marker_str(mk, sizeof mk, rc, timed_out, interrupted);
    printf("%s%s%s\n", CLR ? GRY : "", mk, CLR ? OF : "");
    free(out);
    return rc;
  }
  if(*l == '/') {
    k = xstrdup(l + 1);
    if((v = strchr(k, ' '))) {
      *v++ = 0;
      while(*v == ' ') v++;
      if(!strcmp(k, "model")) { setstr(&MOD, v); A(SSN, "model", S(MOD)); }
      else if(!strcmp(k, "reasoning_effort")) { setstr(&RSN, v); A(SSN, "reasoning_effort", S(RSN)); }
      else if(!strcmp(k, "temperature")) { TEMP = atof(v); A(SSN, "temperature", D(TEMP)); }
      else {
        json_object *old;
        double d;
        json_object_object_get_ex(SSN, k, &old);
        if(old) json_object_object_del(SSN, k);
        if(!strcmp(v, "true")) A(SSN, k, B(1));
        else if(!strcmp(v, "false")) A(SSN, k, B(0));
        else if(strcmp(v, "null")) {
          char *e;
          d = strtod(v, &e);
          if(e == v || *e) A(SSN, k, S(v));
          else if(strpbrk(v, ".eE")) A(SSN, k, D(d));
          else A(SSN, k, N((int)strtol(v, 0, 10)));
        }
      }
      session_save();
      printf("%s = %s\n", k, v);
    } else {
      s = GS(SSN, k);
      if(s) puts(s);
      else {
        json_object *o = G(SSN, k);
        if(o && json_object_get_type(o) == json_type_double) printf("%g\n", json_object_get_double(o));
        else if(o && json_object_get_type(o) == json_type_int) printf("%d\n", json_object_get_int(o));
        else puts(o ? json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN) : "unset");
      }
    }
    free(k);
    return 0;
  }
  return 0;
}

static int dispatch(const char *l) {
  char *cl;
  int rc;
  if(*l != '/' && *l != '!') return ask(l);
  cl = xstrdup(l);
  rtrim(cl);
  rc = command(cl);
  free(cl);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */

int main(int argc, char **argv) {
  char cwd[4096], pb[64], sp[4096], *ln, *ac, *nx, *task;
  const char *e;
  struct stat st;
  FILE *BN;
  size_t jl = 0;
  ssize_t sl;
  int i, one = 0, rc;
  setvbuf(stdout, 0, _IOLBF, 0);
  for(i = 1; i < argc; i++) jl += strlen(argv[i]) + 1;
  task = malloc(jl + 1);
  task[0] = 0;
  for(i = 1; i < argc; i++) { if(i > 1) strcat(task, " "); strcat(task, argv[i]); }
  for(char *q = task; *q; q++) if(!isspace((unsigned char)*q)) { one = 1; break; }
  sl = readlink("/proc/self/exe", sp, sizeof sp - 1);
  if(sl > 0) { sp[sl] = 0; SELF = xstrdup(sp); }
  else SELF = (argc > 0 && argv[0]) ? realpath(argv[0], 0) : 0;
  if(!SELF) SELF = xstrdup((argc > 0 && argv[0]) ? argv[0] : "soloua");
  if(!(e = getenv("SOLOUA_TMPDIR"))) {
    e = getenv("TMPDIR");
    e = e ? e : "/tmp";
    BUF tb; bg(&tb);
    bf(&tb, "%s/soloua", e);
    TMP = tb.p;
  } else TMP = xstrdup(e);
  if(!(e = getenv("SOLOUA_ENDPOINT"))) EP = xstrdup("https://api.kilo.ai/api/openrouter");
  else EP = xstrdup(e);
  for(char *z = EP + strlen(EP); z > EP && z[-1] == '/'; z--) *z = 0;
  if((e = getenv("SOLOUA_TIMEOUT")) && *e) TO = atoi(e);
  if(!(e = getenv("SOLOUA_MODEL"))) MOD = xstrdup("kilo-auto/free");
  else MOD = xstrdup(e);
  if((e = getenv("SOLOUA_TEMP")) && *e) TEMP = atof(e);
  if(!(e = getenv("SOLOUA_REASON")) || !*e) RSN = xstrdup("high");
  else RSN = xstrdup(e);
  if((e = getenv("SOLOUA_API_KEY")) && *e) KEY = xstrdup(e);
  if(getcwd(cwd, sizeof cwd)) {
    size_t n = strlen(cwd) + 32;
    SF = malloc(n);
    snprintf(SF, n, "%s/.soloua_sess.json", cwd);
  }
  SYS = getenv("SOLOUA_SYSPROMPT");
  if(stat(TMP, &st)) mkdir_p(TMP);
  if(!(e = getenv("SHELL")) || access(e, X_OK)) e = access("/bin/bash", X_OK) ? "/bin/sh" : "/bin/bash";
  snprintf(SH, sizeof SH, "%s", e);
  signal(SIGINT, onint);
  signal(SIGPIPE, SIG_IGN);
  rl_signal_event_hook = ci_hook;

  create_session();
  session_load();
  sync_globals_from_session();
  /* Environment overrides saved settings when explicitly present at startup, as in Solo-C. */
  if((e = getenv("SOLOUA_MODEL")) && *e) { setstr(&MOD, e); A(SSN, "model", S(e)); }
  if((e = getenv("SOLOUA_TEMP")) && *e) { TEMP = atof(e); A(SSN, "temperature", D(TEMP)); }
  if((e = getenv("SOLOUA_REASON")) && *e) { setstr(&RSN, e); A(SSN, "reasoning_effort", S(e)); }
  A(SSN, "tools", tool_build_schema());
  if(!G(SSN, "codemode_store") || json_object_get_type(G(SSN, "codemode_store")) != json_type_object)
    A(SSN, "codemode_store", json_object_new_object());
  if(!G(SSN, "custom_tools") || json_object_get_type(G(SSN, "custom_tools")) != json_type_array)
    A(SSN, "custom_tools", json_object_new_array());
  A(SSN, "stream", B(0));
  A(SSN, "tool_choice", S("auto"));
  refresh_system_message();
  session_save();

  if(!isatty(1) || getenv("NO_COLOR")) CLR = 0;
  BN = one ? stderr : stdout;
  fprintf(BN, "%sAgent Soloua ready%s%s [%s | %s | %s]%s\n", CLR ? BLD : "", CLR ? OF : "", CLR ? GRY : "", EP, MOD, RSN, CLR ? OF : "");
  fflush(BN);
  if(one) { IN = 0; rc = dispatch(task); free(task); return rc; }
  free(task);
  while(!QUIT) {
    snprintf(pb, sizeof pb, "\001%s\002> \001%s\002", CLR ? BLD : "", CLR ? OF : "");
    IN = 0;
    if(!(ln = readline(pb))) { puts(""); break; }
    IN = 0;
    ac = ln;
    for(;;) {
      size_t l = strlen(ac);
      if(!l || ac[l - 1] != '\\') break;
      ac[l - 1] = 0;
      if(!(nx = readline("... ")) || IN) {
        IN = 0;
        free(ac);
        ac = 0;
        if(nx) free(nx);
        break;
      }
      ac = realloc(ac, l + strlen(nx) + 2);
      strcpy(ac + l, "\n");
      strcat(ac, nx);
      free(nx);
    }
    if(!ac || IN || !*ac) continue;
    if(*ac != ' ') add_history(ac);
    (void)dispatch(ac);
    free(ac);
  }
  free(EP); free(KEY); free(MOD); free(RSN); free(SF); free(TMP); free(SELF);
  if(SSN) json_object_put(SSN);
  return 0;
}
