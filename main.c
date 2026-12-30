/*
  Soloua: a minimal coding agent with a LuaJIT codemode.
*/
#include "soloua.h"
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <getopt.h>
#include <curl/curl.h>
#include <readline/readline.h>
#include <readline/history.h>

/* Globals shared with util.c / tools.c / codemode.c */
char *TMP = 0;
int TO = 120;
int CLR = 1;
static int TTY = 0;
volatile sig_atomic_t IN = 0;
json_object *SSN = 0;
char SH[256] = "/bin/sh";

static char *EP = 0, *KEY = 0, *MOD = 0, *RSN = 0, *SF = 0, *SYS = 0;
static char *UA = 0, *SESS_HDR = 0, *SDIR = 0;
typedef struct { char *name, *desc, *body; } UCMD;
static UCMD *UCMDS = 0;
static int NUCMD = 0, CUCMD = 0;
typedef struct { char *name, *desc, *path; } SKILL;
static SKILL *SKILLS = 0;
static int NSKILL = 0, CSKILL = 0;
static int QUIT = 0;
static double TEMP = 0.7;
static int VERBOSE = 0;
static int STREAM = 1;
static int REASONING_COLOR = 2;
static int TOOL_COLOR = 4;

#define DEFAULT_USER_AGENT "soloua/" SOLOUA_VERSION
#define DEFAULT_SESSION_HEADER "x-opencode-session"
#define DEFAULT_ENDPOINT "https://example.com"
#define DEFAULT_MODEL "model-id"
#define DEFAULT_REASON "high"
#define DEFAULT_TIMEOUT 120
#define DEFAULT_TEMP 0.7
#define DEFAULT_RESERVE_TOKENS 16384
#define DEFAULT_CUT_AT 0.9

long CFG_CONTEXT_WINDOW = 0; /* 0 = auto (fetch from /models, fallback 128000) */
long CFG_RESERVE_TOKENS = DEFAULT_RESERVE_TOKENS;
double CFG_CUT_AT = DEFAULT_CUT_AT;
static int CFG_SET_MODEL = 0, CFG_SET_TEMP = 0, CFG_SET_REASON = 0, CFG_NO_COLOR = 0;

#define ER (CLR ? "\r\e[K" : "")
#define DIM "\e[2m"
#define GRY "\e[90m"
#define YEL "\e[33m"
#define RED "\e[31m"
#define BLD "\e[1;37m"
#define OF "\e[0m"

static void onint(int s) { (void)s; IN = 1; }
static int ci_hook(void) {
  if(IN) { rl_replace_line("", 1); rl_redisplay(); }
  return 0;
}

static long long jll(json_object *o, const char *k);
static void record_usage(json_object *u);
static void print_reasoning(const char *rs);
static void setstr(char **slot, const char *v) { free(*slot); *slot = xstrdup(v); }
static void rtrim(char *s) { size_t n = strlen(s); while(n && isspace((unsigned char)s[n - 1])) s[--n] = 0; }
static void oneline(char *dst, size_t n, const char *s, size_t max) {
  size_t i = 0;
  if(!n) return;
  if(max >= n) max = n - 1;
  for(; s && s[i] && i < max; i++)
    dst[i] = (s[i] == '\n' || s[i] == '\r') ? ' ' : s[i];
  dst[i] = 0;
}
static int header_text_ok(const char *s) {
  size_t n = strlen(s);
  if(n == 0 || n >= 1024) return 0;
  for(; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if((c < 0x20 && c != '\t') || c == 0x7f) return 0;
  }
  return 1;
}
static int header_name_ok(const char *s) {
  size_t n = strlen(s);
  if(n == 0 || n >= 128) return 0;
  for(; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if(!isalnum(c) && c != '-' && c != '_' && c != '.') return 0;
  }
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Configuration (line-oriented key = value; environment overrides file)     */

static int parse_size_value(const char *s, long *out) {
  if(!s || !*s) return -1;
  char *end = 0;
  errno = 0;
  long long v = strtoll(s, &end, 10);
  if(end == s || errno || v < 0) return -1;
  while(*end == ' ' || *end == '\t') end++;
  long long mul = 1;
  if(*end == 'k' || *end == 'K') { mul = 1024; end++; }
  else if(*end == 'm' || *end == 'M') { mul = 1024 * 1024; end++; }
  while(*end == ' ' || *end == '\t') end++;
  if(*end) return -1;
  if(v > (LLONG_MAX / mul)) return -1;
  *out = (long)(v * mul);
  return 0;
}

static int parse_bool_value(const char *s, int *out) {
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

static int parse_double_value(const char *s, double *out) {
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

/* Configuration schema: one table drives parsing, environment overrides,
   `soloua -C schema/show/init`, /config, and generated config.example. */
typedef enum {
  CK_ENDPOINT, CK_API_KEY, CK_MODEL, CK_REASONING, CK_TEMPERATURE,
  CK_TIMEOUT, CK_SYSTEM_PROMPT, CK_TMPDIR, CK_USER_AGENT,
  CK_SESSION_HEADER, CK_SHELL, CK_NO_COLOR, CK_REASONING_COLOR, CK_TOOL_COLOR,
  CK_VERBOSE, CK_STREAM, CK_CONTEXT_WINDOW,
  CK_RESERVE_TOKENS, CK_CUT_AT, CFG_COUNT
} CFG_KEY;

enum {
  CFG_SECRET = 1u,
  CFG_ENV_EMPTY = 2u,
  CFG_ENV_PRESENCE = 4u
};

enum {
  CFG_SRC_DEFAULT = 0,
  CFG_SRC_CONFIG,
  CFG_SRC_ENV,
  CFG_SRC_SESSION,
  CFG_SRC_RUNTIME
};

typedef struct {
  CFG_KEY id;
  const char *key;
  const char *env;
  const char *type;
  const char *def;
  const char *desc;
  unsigned flags;
} CFG_DEF;

#define CFG_STR_(x) #x
#define CFG_STR(x) CFG_STR_(x)

static const CFG_DEF CFGS[] = {
  { CK_ENDPOINT, "endpoint", "SOLOUA_ENDPOINT", "url", DEFAULT_ENDPOINT,
    "OpenAI-compatible API base URL", 0 },
  { CK_API_KEY, "api_key", "SOLOUA_API_KEY", "secret", "",
    "API key sent as Authorization: Bearer ... (never printed)", CFG_SECRET },
  { CK_MODEL, "model", "SOLOUA_MODEL", "string", DEFAULT_MODEL,
    "Default model ID sent to /chat/completions and /models", 0 },
  { CK_REASONING, "reasoning_effort", "SOLOUA_REASON", "string", DEFAULT_REASON,
    "Default reasoning effort sent to the provider", 0 },
  { CK_TEMPERATURE, "temperature", "SOLOUA_TEMP", "number", CFG_STR(DEFAULT_TEMP),
    "Sampling temperature (finite number)", 0 },
  { CK_TIMEOUT, "timeout", "SOLOUA_TIMEOUT", "integer", CFG_STR(DEFAULT_TIMEOUT),
    "Default bash command timeout in seconds (<= 0 disables)", 0 },
  { CK_SYSTEM_PROMPT, "system_prompt", "SOLOUA_SYSPROMPT", "string", "",
    "Replace the built-in system prompt (empty keeps built-in)", 0 },
  { CK_TMPDIR, "tmpdir", "SOLOUA_TMPDIR", "path", "",
    "Temp/truncated-output directory (empty uses $TMPDIR/soloua or /tmp/soloua)", 0 },
  { CK_USER_AGENT, "user_agent", "SOLOUA_USER_AGENT", "string", DEFAULT_USER_AGENT,
    "HTTP User-Agent header", 0 },
  { CK_SESSION_HEADER, "session_header", "SOLOUA_SESSION_HEADER", "string", DEFAULT_SESSION_HEADER,
    "Header carrying the session ID (empty disables it)", CFG_ENV_EMPTY },
  { CK_SHELL, "shell", "SOLOUA_SHELL", "path", "",
    "Shell executable for bash (empty auto-detects /bin/bash, $SHELL, /bin/sh)", 0 },
  { CK_NO_COLOR, "no_color", "NO_COLOR", "bool", "false",
    "Disable ANSI colors; any NO_COLOR environment variable forces off", CFG_ENV_PRESENCE },
  { CK_REASONING_COLOR, "reasoning_color", "SOLOUA_REASONING_COLOR", "color", "2",
    "ANSI 256-color index (0..255) for reasoning text in compact status", 0 },
  { CK_TOOL_COLOR, "tool_color", "SOLOUA_TOOL_COLOR", "color", "4",
    "ANSI 256-color index (0..255) for tool use text in compact status", 0 },
  { CK_VERBOSE, "verbose", "SOLOUA_VERBOSE", "bool", "false",
    "Detailed progress output; false (default) selects compact reasoning and tool-call lines", 0 },
  { CK_STREAM, "stream", "SOLOUA_STREAM", "bool", "true",
    "Request SSE streaming from chat/completions; false uses one JSON response", 0 },
  { CK_CONTEXT_WINDOW, "context_window", "SOLOUA_CONTEXT_WINDOW", "size|auto", "auto",
    "Model context window tokens, k/m suffixes, or auto (reads /models, fallback 128000)", 0 },
  { CK_RESERVE_TOKENS, "reserve_tokens", "SOLOUA_RESERVE_TOKENS", "size",
    CFG_STR(DEFAULT_RESERVE_TOKENS), "Tokens reserved for the model reply", 0 },
  { CK_CUT_AT, "cut_at", "SOLOUA_CUT_AT", "ratio (0..1]", CFG_STR(DEFAULT_CUT_AT),
    "Compaction trigger ratio; must satisfy 0 < cut_at <= 1", 0 },
};

static unsigned char CFG_SRC[CFG_COUNT];
const char *CFG_FILE_ARG = 0;
static char *CFG_FILE = 0;
static int CFG_FILE_LOADED = 0;

static const CFG_DEF *cfg_find(const char *key) {
  if(!key) return 0;
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++)
    if(!strcmp(CFGS[i].key, key)) return &CFGS[i];
  return 0;
}

static const char *cfg_source_name(unsigned char src) {
  switch(src) {
    case CFG_SRC_CONFIG: return "config";
    case CFG_SRC_ENV: return "env";
    case CFG_SRC_SESSION: return "session";
    case CFG_SRC_RUNTIME: return "runtime";
    default: return "default";
  }
}

static char *config_xdg_file(void) {
  const char *xdg = getenv("XDG_CONFIG_HOME");
  if(!xdg || !*xdg) return 0;
  char *d = path_join(xdg, "soloua");
  char *p = path_join(d, "config");
  free(d);
  return p;
}

static char *config_home_file(void) {
  const char *home = getenv("HOME");
  if(!home || !*home) return 0;
  char *base = path_join(home, ".config");
  char *d = path_join(base, "soloua");
  char *p = path_join(d, "config");
  free(base);
  free(d);
  return p;
}

static char *config_file_path(void) {
  if(CFG_FILE_ARG && *CFG_FILE_ARG) return xstrdup(CFG_FILE_ARG);
  const char *cfg = getenv("SOLOUA_CONFIG");
  if(cfg && *cfg) return xstrdup(cfg);
  char *p = config_xdg_file();
  return p ? p : config_home_file();
}

static int apply_text_setting(const CFG_DEF *def, int source, const char *where, const char *val) {
  int changed = 0;
  switch(def->id) {
    case CK_ENDPOINT:
      if(*val) { setstr(&EP, val); changed = 1; }
      break;
    case CK_API_KEY:
      if(*val) { setstr(&KEY, val); changed = 1; }
      break;
    case CK_MODEL:
      if(*val) { setstr(&MOD, val); if(source != CFG_SRC_DEFAULT) CFG_SET_MODEL = 1; changed = 1; }
      break;
    case CK_REASONING:
      if(*val) { setstr(&RSN, val); if(source != CFG_SRC_DEFAULT) CFG_SET_REASON = 1; changed = 1; }
      break;
    case CK_SYSTEM_PROMPT:
      if(*val) { setstr(&SYS, val); changed = 1; }
      break;
    case CK_TMPDIR:
      if(*val) { setstr(&TMP, val); changed = 1; }
      break;
    case CK_USER_AGENT:
      if(*val) {
        if(header_text_ok(val)) { setstr(&UA, val); changed = 1; }
        else fprintf(stderr, "soloua: %s: invalid user_agent\n", where);
      }
      break;
    case CK_SESSION_HEADER:
      if(!*val) { setstr(&SESS_HDR, ""); changed = 1; }
      else if(header_name_ok(val)) { setstr(&SESS_HDR, val); changed = 1; }
      else fprintf(stderr, "soloua: %s: invalid session_header\n", where);
      break;
    case CK_SHELL:
      if(*val) {
        if(strlen(val) >= sizeof SH) fprintf(stderr, "soloua: %s: shell path too long\n", where);
        else if(access(val, X_OK)) fprintf(stderr, "soloua: %s: shell not executable \"%s\"\n", where, val);
        else { snprintf(SH, sizeof SH, "%s", val); changed = 1; }
      }
      break;
    default: break;
  }
  return changed;
}

static int apply_numeric_setting(const CFG_DEF *def, int source, const char *where, const char *val) {
  int changed = 0;
  switch(def->id) {
    case CK_TEMPERATURE: {
      double d = 0;
      if(!parse_double_value(val, &d)) {
        fprintf(stderr, "soloua: %s: invalid temperature \"%s\"\n", where, val);
        break;
      }
      TEMP = d;
      if(source != CFG_SRC_DEFAULT) CFG_SET_TEMP = 1;
      changed = 1;
      break;
    }
    case CK_TIMEOUT: {
      char *end = 0;
      errno = 0;
      long v = strtol(val, &end, 10);
      while(end && (*end == ' ' || *end == '\t')) end++;
      if(end == val || errno || (end && *end) || v < INT_MIN || v > INT_MAX) {
        fprintf(stderr, "soloua: %s: invalid timeout \"%s\"\n", where, val);
        break;
      }
      TO = (int)v;
      changed = 1;
      break;
    }
    case CK_NO_COLOR: {
      int b = 0;
      if(parse_bool_value(val, &b)) { CFG_NO_COLOR = b; changed = 1; }
      else fprintf(stderr, "soloua: %s: invalid no_color \"%s\"\n", where, val);
      break;
    }
    case CK_REASONING_COLOR:
    case CK_TOOL_COLOR: {
      char *end = 0;
      long v;
      errno = 0;
      v = strtol(val, &end, 10);
      while(end && (*end == ' ' || *end == '\t')) end++;
      if(end == val || errno || (end && *end) || v < 0 || v > 255) {
        fprintf(stderr, "soloua: %s: invalid %s \"%s\" (use 0..255)\n",
                where, def->key, val);
        break;
      }
      if(def->id == CK_REASONING_COLOR) REASONING_COLOR = (int)v;
      else TOOL_COLOR = (int)v;
      changed = 1;
      break;
    }
    case CK_VERBOSE: {
      int b = 1;
      if(parse_bool_value(val, &b)) { VERBOSE = b; changed = 1; }
      else fprintf(stderr, "soloua: %s: invalid verbose \"%s\"\n", where, val);
      break;
    }
    case CK_STREAM: {
      int b = 1;
      if(parse_bool_value(val, &b)) { STREAM = b; changed = 1; }
      else fprintf(stderr, "soloua: %s: invalid stream \"%s\"\n", where, val);
      break;
    }
    case CK_CONTEXT_WINDOW:
      if(!strcasecmp(val, "auto")) { CFG_CONTEXT_WINDOW = 0; changed = 1; }
      else {
        long v = 0;
        if(parse_size_value(val, &v) != 0 || v <= 0) {
          fprintf(stderr, "soloua: %s: invalid context_window \"%s\"\n", where, val);
          break;
        }
        CFG_CONTEXT_WINDOW = v;
        changed = 1;
      }
      break;
    case CK_RESERVE_TOKENS: {
      long v = 0;
      if(parse_size_value(val, &v) != 0) {
        fprintf(stderr, "soloua: %s: invalid reserve_tokens \"%s\"\n", where, val);
        break;
      }
      CFG_RESERVE_TOKENS = v;
      changed = 1;
      break;
    }
    case CK_CUT_AT: {
      double d = 0;
      if(!parse_double_value(val, &d) || !(d > 0.0 && d <= 1.0)) {
        fprintf(stderr, "soloua: %s: invalid cut_at \"%s\" (must be > 0 and <= 1)\n", where, val);
        break;
      }
      CFG_CUT_AT = d;
      changed = 1;
      break;
    }
    default: break;
  }
  return changed;
}

static void apply_setting(int source, const char *where, const char *key, const char *val) {
  const CFG_DEF *def = cfg_find(key);
  if(!def) {
    fprintf(stderr, "soloua: %s: unknown config key \"%s\" (run: soloua -C schema)\n", where, key);
    return;
  }
  if(!*val && def->id != CK_SESSION_HEADER) return;
  int changed = apply_text_setting(def, source, where, val);
  if(!changed) changed = apply_numeric_setting(def, source, where, val);
  if(changed) CFG_SRC[def->id] = (unsigned char)source;
}

static void load_defaults(void) {
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++) {
    const CFG_DEF *d = &CFGS[i];
    apply_setting(CFG_SRC_DEFAULT, "default", d->key, d->def ? d->def : "");
  }
}

static void load_config_file(void) {
  free(CFG_FILE);
  CFG_FILE = config_file_path();
  CFG_FILE_LOADED = 0;
  if(!CFG_FILE) return;
  size_t len = 0; int err = 0;
  char *data = read_file_all(CFG_FILE, &len, &err);
  if(!data) return;
  CFG_FILE_LOADED = 1;
  char *p = data;
  char *end = data + len;
  while(p < end) {
    char *nl = memchr(p, '\n', (size_t)(end - p));
    size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
    if(ll && p[ll - 1] == '\r') ll--;
    char *line = xstrndup(p, ll);
    char *hash = strchr(line, '#');
    if(hash) *hash = 0;
    char *s = line;
    while(*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while(e > s && isspace((unsigned char)e[-1])) *--e = 0;
    if(*s) {
      char *eq = strchr(s, '=');
      if(!eq) {
        fprintf(stderr, "soloua: %s: expected key = value, got \"%s\"\n", CFG_FILE, s);
      } else {
        *eq = 0;
        char *k = s;
        char *ke = k + strlen(k);
        while(ke > k && isspace((unsigned char)ke[-1])) *--ke = 0;
        char *v = eq + 1;
        while(*v && isspace((unsigned char)*v)) v++;
        apply_setting(CFG_SRC_CONFIG, CFG_FILE, k, v);
      }
    }
    free(line);
    if(!nl) break;
    p = nl + 1;
  }
  free(data);
}

static void load_env_overrides(void) {
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++) {
    const CFG_DEF *def = &CFGS[i];
    if(!def->env) continue;
    if(def->flags & CFG_ENV_PRESENCE) {
      if(getenv(def->env)) apply_setting(CFG_SRC_ENV, def->env, def->key, "1");
      continue;
    }
    const char *v = getenv(def->env);
    if(!v) continue;
    if(!*v && !(def->flags & CFG_ENV_EMPTY)) continue;
    apply_setting(CFG_SRC_ENV, def->env, def->key, v);
  }
}

static const char *cfg_default_label(const CFG_DEF *def) {
  if(def->def && *def->def) return def->def;
  switch(def->id) {
    case CK_API_KEY: return "(unset)";
    case CK_SYSTEM_PROMPT: return "(built-in)";
    case CK_TMPDIR: return "(auto)";
    case CK_SHELL: return "(auto)";
    default: return "(empty)";
  }
}

static void config_usage(FILE *f) {
  fprintf(f, "Usage: soloua -C <path|schema|show|init>\n");
  fprintf(f, "       soloua --config-info=<path|schema|show|init>\n");
  fprintf(f, "  path    show config lookup order, selected file and load state\n");
  fprintf(f, "  schema  list every key, type, default and environment variable\n");
  fprintf(f, "  show    show effective values and where they came from (default)\n");
  fprintf(f, "  init    print a commented configuration template to stdout\n");
  fprintf(f, "Combine with -c/--config <file> to inspect a specific config file.\n");
  fprintf(f, "In the REPL: /config [path|schema|show|init]\n");
}

static void config_lookup_docs(const char *prefix) {
  static const char *const lines[] = {
    "Config file lookup (first match wins):",
    "  1. -c/--config (the file itself), when given",
    "  2. $SOLOUA_CONFIG (the file itself), when set and non-empty",
    "  3. $XDG_CONFIG_HOME/soloua/config, when XDG_CONFIG_HOME is set and non-empty",
    "  4. $HOME/.config/soloua/config, when HOME is set and non-empty",
    "  5. otherwise no config file is read",
    0
  };
  for(int i = 0; lines[i]; i++) printf("%s%s\n", prefix ? prefix : "", lines[i]);
}

static void config_schema_info(void) {
  puts("Soloua configuration schema");
  puts("Format: one key = value per line; '#' starts a comment. Surrounding whitespace is trimmed;");
  puts("there is no quoting or multiline syntax. Empty values keep the default except session_header,");
  puts("where empty disables the header. Unknown keys and invalid values are rejected.");
  puts("Precedence: defaults < config file < environment < resumed session file (model, reasoning_effort, temperature) < runtime commands.");
  puts("");
  config_lookup_docs(0);
  puts("");
  printf("%-18s %-13s %-22s %-22s %s\n", "key", "type", "default", "environment", "description");
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++) {
    const CFG_DEF *d = &CFGS[i];
    printf("  %-16s %-13s %-22s %-22s %s\n", d->key, d->type, cfg_default_label(d),
           d->env ? d->env : "-", d->desc);
    if(d->flags & CFG_SECRET) printf("  %-16s never printed by config show; keep it out of version control\n", "");
  }
}

static void config_init_info(void) {
  puts("# Soloua configuration template (generated by `soloua -C init`)");
  puts("#");
  puts("# Format: one key = value per line; '#' starts a comment; no quoting or multiline values.");
  puts("# Precedence: defaults < config file < environment < resumed session file < runtime commands.");
  puts("#");
  config_lookup_docs("# ");
  puts("# Empty values keep the default except session_header (empty disables it).");
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++) {
    const CFG_DEF *d = &CFGS[i];
    puts("");
    printf("# %s\n", d->desc);
    if(d->env) printf("# Environment variable: %s\n", d->env);
    if(d->flags & CFG_SECRET) puts("# Keep this file private; do not commit a real key.");
    printf("%s =%s%s\n", d->key, (d->def && *d->def) ? " " : "", d->def ? d->def : "");
  }
}

static void config_print_lookup_order(void) {
  int n = 1, selected = 0;
  const char *cfg = getenv("SOLOUA_CONFIG");
  int has_cfg = cfg && *cfg;
  char *xp = config_xdg_file();
  char *hp = config_home_file();
  if(CFG_FILE_ARG && *CFG_FILE_ARG) {
    printf("  %d. -c/--config = %s (selected)\n", n++, CFG_FILE_ARG);
    selected = 1;
  }
  printf("  %d. $SOLOUA_CONFIG = %s%s\n", n++, has_cfg ? cfg : "(unset)",
         has_cfg ? (selected ? "" : " (selected)") : "");
  if(has_cfg && !selected) selected = 1;
  printf("  %d. $XDG_CONFIG_HOME/soloua/config = %s%s\n", n++, xp ? xp : "(skip)",
         xp && !selected ? " (selected)" : "");
  if(xp && !selected) selected = 1;
  printf("  %d. $HOME/.config/soloua/config = %s%s\n", n++, hp ? hp : "(skip)",
         hp && !selected ? " (selected)" : "");
  printf("  %d. otherwise no config file\n", n);
  free(xp);
  free(hp);
}

static void config_path_info(void) {
  char *sel = config_file_path();
  puts("Config file lookup (first match wins):");
  config_print_lookup_order();
  if(!sel) puts("selected config file: (none)");
  else {
    printf("selected config file: %s\n", sel);
    if(CFG_FILE && !strcmp(CFG_FILE, sel) && CFG_FILE_LOADED) puts("state: loaded");
    else if(path_exists(sel)) puts("state: present (not loaded)");
    else puts("state: not found");
  }
  char *d = config_dir();
  printf("config dir: %s\n", d ? d : "(none)");
  free(d);
  free(sel);
}

static void config_show_info(void) {
  puts("Effective configuration (source in parentheses):");
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++) {
    const CFG_DEF *d = &CFGS[i];
    char buf[256];
    const char *val = buf;
    switch(d->id) {
      case CK_ENDPOINT: val = EP && *EP ? EP : "<unset>"; break;
      case CK_API_KEY:
        if(KEY && *KEY) snprintf(buf, sizeof buf, "<set, %zu chars>", strlen(KEY));
        else snprintf(buf, sizeof buf, "<unset>");
        break;
      case CK_MODEL: val = MOD && *MOD ? MOD : "<unset>"; break;
      case CK_REASONING: val = RSN && *RSN ? RSN : "<unset>"; break;
      case CK_TEMPERATURE: snprintf(buf, sizeof buf, "%g", TEMP); break;
      case CK_TIMEOUT: snprintf(buf, sizeof buf, "%d", TO); break;
      case CK_SYSTEM_PROMPT:
        if(SYS && *SYS) {
          char one[180];
          oneline(one, sizeof one, SYS, sizeof one - 1);
          if(strlen(SYS) > strlen(one)) snprintf(buf, sizeof buf, "%s... (%zu chars)", one, strlen(SYS));
          else snprintf(buf, sizeof buf, "%s", one);
        } else snprintf(buf, sizeof buf, "<built-in>");
        break;
      case CK_TMPDIR: val = TMP && *TMP ? TMP : "<auto>"; break;
      case CK_USER_AGENT: val = UA && *UA ? UA : "<unset>"; break;
      case CK_SESSION_HEADER: val = SESS_HDR && *SESS_HDR ? SESS_HDR : "<disabled>"; break;
      case CK_SHELL: val = SH[0] ? SH : "<auto>"; break;
      case CK_NO_COLOR: val = CFG_NO_COLOR ? "true" : "false"; break;
      case CK_REASONING_COLOR: snprintf(buf, sizeof buf, "%d", REASONING_COLOR); break;
      case CK_TOOL_COLOR: snprintf(buf, sizeof buf, "%d", TOOL_COLOR); break;
      case CK_VERBOSE: val = VERBOSE ? "true" : "false"; break;
      case CK_STREAM: val = STREAM ? "true" : "false"; break;
      case CK_CONTEXT_WINDOW:
        if(CFG_CONTEXT_WINDOW > 0) snprintf(buf, sizeof buf, "%ld", CFG_CONTEXT_WINDOW);
        else snprintf(buf, sizeof buf, "auto");
        break;
      case CK_RESERVE_TOKENS: snprintf(buf, sizeof buf, "%ld", CFG_RESERVE_TOKENS); break;
      case CK_CUT_AT: snprintf(buf, sizeof buf, "%g", CFG_CUT_AT); break;
      default: val = "<unset>"; break;
    }
    printf("  %-16s = %s (%s)\n", d->key, val, cfg_source_name(CFG_SRC[d->id]));
  }
}

/* ------------------------------------------------------------------------- */
/* HTTP provider shim (OpenAI-compatible /chat/completions and /models)      */

static size_t wcb(void *c, size_t s, size_t n, void *u) { ba((BUF *)u, c, s * n); return s * n; }

static struct curl_slist *provider_headers(const char *accept) {
  struct curl_slist *h = 0;
  char a[4096];
  h = curl_slist_append(h, "Content-Type: application/json");
  snprintf(a, sizeof a, "Accept: %s", accept ? accept : "application/json");
  h = curl_slist_append(h, a);
  snprintf(a, sizeof a, "User-Agent: %s", (UA && *UA) ? UA : DEFAULT_USER_AGENT);
  h = curl_slist_append(h, a);
  if(SESS_HDR && *SESS_HDR && SSN) {
    const char *sid = GS(SSN, "session_id");
    if(sid && *sid) {
      snprintf(a, sizeof a, "%s: %s", SESS_HDR, sid);
      h = curl_slist_append(h, a);
    }
  }
  if(KEY && *KEY) {
    snprintf(a, sizeof a, "Authorization: Bearer %s", KEY);
    h = curl_slist_append(h, a);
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
  read_fd_until(fd, &b, dl, st);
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
  if(st == 1 || st == 2 || IN) kill(k, SIGKILL);
  waitpid(k, 0, 0);
  r = n > 0 && buf ? json_tokener_parse(buf) : 0;
  free(buf);
  if(!r || json_object_get_type(r) != json_type_object) {
    if(r) json_object_put(r);
    r = json_object_new_object();
    A(r, "status", N(599));
    A(r, "success", B(0));
    A(r, "error", S(st == 2 ? "request timed out" : (st == 1 || IN) ? "request interrupted" : "no response"));
    A(r, "content", S(""));
  }
  return r;
}


/* Compact-mode live status: one line for consecutive tool uses and one for
   accumulated reasoning, redrawn in place on a terminal. */
typedef struct {
  int tools;
  BUF names;
  size_t reason_len;
  BUF reason_tail;
  int drawn;
  double last_draw;
} STATUS;

static STATUS ST;

static int term_width(void) {
  struct winsize ws;
  const char *c;
  int v;
  if(isatty(1) && ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
  c = getenv("COLUMNS");
  v = c ? atoi(c) : 0;
  return v > 0 ? v : 120;
}

static void trunc_text(char *dst, size_t dn, const char *src, size_t max) {
  size_t len, keep;
  if(!dn) return;
  if(!src) src = "";
  len = strlen(src);
  if(max > dn - 1) max = dn - 1;
  if(len <= max) { memcpy(dst, src, len + 1); return; }
  if(max < 4) {
    if(max > len) max = len;
    memcpy(dst, src, max);
    dst[max] = 0;
    return;
  }
  keep = max - 3;
  while(keep > 0 && ((unsigned char)src[keep] & 0xC0) == 0x80) keep--;
  memcpy(dst, src, keep);
  memcpy(dst + keep, "...", 4);
}

static void suffix_ellipsis(char *dst, size_t dn, const char *src, size_t max) {
  size_t len, keep, start;
  if(!dn) return;
  if(!src) src = "";
  len = strlen(src);
  if(max > dn - 1) max = dn - 1;
  if(len <= max) { memcpy(dst, src, len + 1); return; }
  if(max < 4) {
    start = len - max;
    while(start < len && ((unsigned char)src[start] & 0xC0) == 0x80) start++;
    memcpy(dst, src + start, len - start);
    dst[len - start] = 0;
    return;
  }
  keep = max - 3;
  start = len - keep;
  while(start < len && ((unsigned char)src[start] & 0xC0) == 0x80) start++;
  keep = len - start;
  memcpy(dst, src + start, keep);
  memcpy(dst + keep, "...", 4);
}

static void fmt_compact(char *out, size_t n, long long v) {
  const char *unit = "";
  char num[32];
  double d;
  size_t len;
  if(v < 0) { snprintf(out, n, "%lld", v); return; }
  if(v >= 1000000000LL) { d = (double)v / 1000000000.0; unit = "b"; }
  else if(v >= 1000000LL) { d = (double)v / 1000000.0; unit = "m"; }
  else if(v >= 1000LL) { d = (double)v / 1000.0; unit = "k"; }
  else { snprintf(out, n, "%lld", v); return; }
  snprintf(num, sizeof num, "%.1f", d);
  len = strlen(num);
  if(len >= 2 && num[len - 1] == '0' && num[len - 2] == '.') num[len - 2] = 0;
  snprintf(out, n, "%s%s", num, unit);
}

static void fmt_duration(char *out, size_t n, double secs) {
  long long s;
  if(secs < 0) secs = 0;
  if(secs < 60.0) { snprintf(out, n, "%.2fs", secs); return; }
  s = (long long)secs;
  if(s < 3600) snprintf(out, n, "%lldm%llds", s / 60, s % 60);
  else if(s < 86400) snprintf(out, n, "%lldh%lldm", s / 3600, (s % 3600) / 60);
  else snprintf(out, n, "%lldd%lldh", s / 86400, (s % 86400) / 3600);
}

static void buf_keep_tail(BUF *b, size_t max) {
  size_t drop;
  if(b->n <= max) return;
  drop = b->n - max;
  while(b->p[drop] && ((unsigned char)b->p[drop] & 0xC0) == 0x80) drop++;
  memmove(b->p, b->p + drop, b->n - drop + 1);
  b->n -= drop;
}

static void status_build_tool(char *line, size_t ln) {
  int width = term_width();
  size_t max = width > 1 ? (size_t)width - 1 : 0;
  char full[8192];
  if(!ln) return;
  line[0] = 0;
  if(!max || ST.tools <= 0) return;
  snprintf(full, sizeof full, "--- tool use(%d): %s", ST.tools, ST.names.n ? ST.names.p : "");
  trunc_text(line, ln, full, max);
}

static void status_build_reason(char *line, size_t ln) {
  int width = term_width();
  size_t max = width > 1 ? (size_t)width - 1 : 0;
  char cnt[32], prefix[96], content[2048], rs[2048], full[4096];
  size_t plen;
  if(!ln) return;
  line[0] = 0;
  if(!max || ST.reason_len <= 0) return;
  fmt_compact(cnt, sizeof cnt, (long long)ST.reason_len);
  snprintf(prefix, sizeof prefix, "--- Reasoning(%s): ", cnt);
  oneline(content, sizeof content, ST.reason_tail.n ? ST.reason_tail.p : "", sizeof content - 1);
  plen = strlen(prefix);
  if(plen >= max) {
    trunc_text(line, ln, prefix, max);
    return;
  }
  suffix_ellipsis(rs, sizeof rs, content, max - plen);
  snprintf(full, sizeof full, "%s%s", prefix, rs);
  trunc_text(line, ln, full, max);
}

static void status_emit_line(const char *line, int color) {
  if(!line || !*line) return;
  if(!CLR) { fputs(line, stdout); return; }
  printf("\e[38;5;%dm", color);
  fputs(line, stdout);
  fputs(OF, stdout);
}

static void status_reset_state(void) {
  ST.tools = 0;
  if(ST.names.p) ST.names.p[0] = 0;
  ST.names.n = 0;
  ST.reason_len = 0;
  if(ST.reason_tail.p) ST.reason_tail.p[0] = 0;
  ST.reason_tail.n = 0;
  ST.last_draw = 0;
}

static void status_erase(void) {
  int i;
  if(!TTY || !ST.drawn) return;
  for(i = 0; i < ST.drawn; i++) {
    printf("\r\e[K");
    if(i + 1 < ST.drawn) printf("\e[1A");
  }
  fflush(stdout);
  ST.drawn = 0;
}

static void status_draw(int force) {
  char tl[4096], rl[4096];
  int n = 0;
  double now;
  if(!TTY) return;
  now = now_mono();
  if(!force && ST.last_draw > 0 && now - ST.last_draw < 0.05) return;
  status_build_tool(tl, sizeof tl);
  status_build_reason(rl, sizeof rl);
  status_erase();
  if(!tl[0] && !rl[0]) return;
  if(tl[0]) { status_emit_line(tl, TOOL_COLOR); n++; }
  if(tl[0] && rl[0]) putchar('\n');
  if(rl[0]) { status_emit_line(rl, REASONING_COLOR); n++; }
  fflush(stdout);
  ST.drawn = n;
  ST.last_draw = now;
}

static void status_add_tool(const char *name) {
  char clean[128];
  if(!name || !*name) return;
  oneline(clean, sizeof clean, name, sizeof clean - 1);
  if(!*clean) return;
  ST.tools++;
  if(ST.names.n) bs(&ST.names, ", ");
  bs(&ST.names, clean);
  status_draw(1);
}

static void status_add_reasoning(const char *txt) {
  if(!txt || !*txt) return;
  ST.reason_len += strlen(txt);
  bs(&ST.reason_tail, txt);
  buf_keep_tail(&ST.reason_tail, 1024);
  status_draw(0);
}

static void status_commit(void) {
  char tl[4096], rl[4096];
  if(TTY) {
    status_draw(1);
    if(ST.drawn) {
      putchar('\n');
      fflush(stdout);
      ST.drawn = 0;
    }
  } else {
    status_build_tool(tl, sizeof tl);
    status_build_reason(rl, sizeof rl);
    if(tl[0]) {
      status_emit_line(tl, TOOL_COLOR);
      putchar('\n');
    }
    if(rl[0]) {
      status_emit_line(rl, REASONING_COLOR);
      putchar('\n');
    }
    fflush(stdout);
  }
  status_reset_state();
}

static void status_free(void) {
  bfree(&ST.names);
  bfree(&ST.reason_tail);
  memset(&ST, 0, sizeof ST);
}

typedef struct {
  BUF in_line;
  BUF event;
  BUF content;
  BUF reasoning;
  BUF reasoning_content;
  BUF model;
  json_object *tool_calls;
  json_object *usage;
  int reasoning_started;
  int reasoning_open;
  int reasoning_done;
  int saw_event;
  int done;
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
  if(!txt || !*txt || s->reasoning_done) return;
  if(!s->reasoning_started) {
    s->reasoning_started = 1;
    if(VERBOSE) {
      printf("\n%s--- reasoning start ---%s\n%s", CLR ? GRY : "", CLR ? OF : "", CLR ? GRY : "");
      fflush(stdout);
      s->reasoning_open = 1;
    }
  }
  if(VERBOSE) {
    printf("%s", txt);
    fflush(stdout);
  } else status_add_reasoning(txt);
}

static void sread_reasoning_end(SREAD *s) {
  if(s->reasoning_done || !s->reasoning_started) return;
  s->reasoning_done = 1;
  if(VERBOSE) {
    if(s->reasoning_open) {
      printf("%s\n%s--- reasoning end ---%s\n\n", CLR ? OF : "", CLR ? GRY : "", CLR ? OF : "");
      fflush(stdout);
      s->reasoning_open = 0;
    }
  } else status_draw(1);
}

static void sread_content(SREAD *s, const char *txt) {
  if(!txt || !*txt) return;
  sread_reasoning_end(s);
  if(!VERBOSE) status_commit();
  printf("%s", txt);
  fflush(stdout);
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
  if(!data[0]) return;
  if(!strcmp(data, "[DONE]")) { s->done = 1; return; }
  o = json_tokener_parse(data);
  data[0] = 0;
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    if(!s->saw_event && !s->error[0]) snprintf(s->error, sizeof s->error, "invalid streaming event");
    return;
  }
  s->saw_event = 1;
  err = G(o, "error");
  if(err && json_object_get_type(err) != json_type_null) {
    const char *msg = GS(err, "message");
    if(!msg && json_object_get_type(err) == json_type_string) msg = json_object_get_string(err);
    if(!s->error[0]) snprintf(s->error, sizeof s->error, "%s", msg ? msg : "stream error");
  }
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
      if(rc && *rc) { bs(&s->reasoning_content, rc); sread_reasoning(s, rc); }
      if(rr && *rr) {
        bs(&s->reasoning, rr);
        if(!(rc && *rc)) sread_reasoning(s, rr);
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
  if(s->content.n && s->content.p[s->content.n - 1] != '\n') {
    putchar('\n');
    fflush(stdout);
  }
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

static json_object *hq_chat(const char *body, int *live) {
  int f[2], st = 0, eof = 0, have_hdr = 0, is_sse = 0, status = 0, success = 0;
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
  while(!eof && !IN) {
    fd_set fs;
    struct timeval tv = { 0, 100000 };
    int r;
    FD_ZERO(&fs);
    FD_SET(f[0], &fs);
    r = select(f[0] + 1, &fs, 0, 0, &tv);
    if(r > 0 && FD_ISSET(f[0], &fs)) {
      char tmp[65536];
      ssize_t n = read(f[0], tmp, sizeof tmp);
      if(n > 0) ba(&pend, tmp, (size_t)n);
      else eof = 1;
    } else if(r < 0 && errno != EINTR) eof = 1;
    if(!have_hdr) {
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
          have_hdr = 1;
          status = GN(hdr, "status", 0);
          ctype = GS(hdr, "content_type");
          if(!ctype) ctype = "";
          success = status >= 200 && status < 300;
          is_sse = success && strstr(ctype, "event-stream") != 0;
          if(is_sse) {
            *live = 1;
            if(VERBOSE) {
              printf("%s", ER);
              fflush(stdout);
            }
          }
        } else if(hdr) {
          json_object_put(hdr);
          hdr = 0;
        }
      }
    }
    if(have_hdr && pend.n) {
      if(is_sse) { sread_feed(&sr, pend.p, pend.n); pend.n = 0; pend.p[0] = 0; }
      else { ba(&rawbody, pend.p, pend.n); pend.n = 0; pend.p[0] = 0; }
    }
  }
  if(IN) st = 1;
  close(f[0]);
  if(st == 1 || IN) kill(k, SIGKILL);
  waitpid(k, 0, 0);
  bfree(&pend);
  if(have_hdr && is_sse) {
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
  } else if(!hdr || json_object_get_type(hdr) != json_type_object) {
    A(d, "status", N(599));
    A(d, "success", B(0));
    A(d, "error", S("no response"));
    A(d, "content", S(""));
  } else {
    herr = GS(hdr, "error");
    if(!status && herr && *herr) status = 599;
    A(d, "status", N(status));
    if(is_sse) {
      if(sr.error[0]) {
        A(d, "success", B(0));
        A(d, "error", S(sr.error));
        A(d, "content", S(""));
      } else if(sr.saw_event) {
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

static void provider_error_msg(const char *method, const char *path, const char *msg, const char *body) {
  char snip[300];
  oneline(snip, sizeof snip, body ? body : "", 260);
  printf("%s--- provider error: %s %s%s -> %s%s%s%s\n", CLR ? RED : "", method,
         EP ? EP : "", path ? path : "", msg ? msg : "request failed",
         snip[0] ? ": " : "", snip, CLR ? OF : "");
  fflush(stdout);
}

/* Print one uniform diagnostic for a failed provider request. Returns 1 on success. */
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
    } else {
      flush_image_attachments(out, &pending);
      json_object_array_add(out, copy_message_without_images(m));
    }
  }
  flush_image_attachments(out, &pending);
  return out;
}

static char *request_body(void) {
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

/* ------------------------------------------------------------------------- */
/* Session                                                                   */

static int session_has_conversation(json_object *o) {
  json_object *ms = o ? G(o, "messages") : 0;
  if(!ms || json_object_get_type(ms) != json_type_array) return 0;
  for(size_t i = 0; i < json_object_array_length(ms); i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    if(role && (!strcmp(role, "user") || !strcmp(role, "assistant"))) return 1;
  }
  return 0;
}

void session_save(void) {
  const char *j, *sid;
  if(!SSN || !SF) return;
  j = json_object_to_json_string_ext(SSN, JSON_C_TO_STRING_PRETTY);
  if(!j) return;
  write_file_all(SF, j, strlen(j), 0);
  sid = GS(SSN, "session_id");
  if(SDIR && *SDIR && sid && *sid && session_has_conversation(SSN)) {
    char *mp = malloc(strlen(SDIR) + strlen(sid) + 8);
    if(mp) {
      sprintf(mp, "%s/%s.json", SDIR, sid);
      mkdir_p(SDIR);
      write_file_all(mp, j, strlen(j), 1);
      free(mp);
    }
  }
}

static json_object *read_json_object_file(const char *path) {
  if(!path) return 0;
  size_t len = 0;
  int err = 0;
  char *b = read_file_all(path, &len, &err);
  if(!b) return 0;
  json_object *o = json_tokener_parse(b);
  free(b);
  if(!o || json_object_get_type(o) != json_type_object) {
    if(o) json_object_put(o);
    return 0;
  }
  return o;
}

static int session_load_file(const char *path) {
  json_object *o = read_json_object_file(path);
  if(!o) return 0;
  json_object *m = G(o, "messages");
  if(!m || json_object_get_type(m) != json_type_array) {
    json_object_put(o);
    return 0;
  }
  if(SSN) json_object_put(SSN);
  SSN = o;
  /* Custom tools live only in tools.json layers; drop legacy session copies. */
  json_object_object_del(SSN, "custom_tools");
  return 1;
}

static void session_load(void) { session_load_file(SF); }

static void append_limited_file(BUF *b, const char *path, const char *pre, const char *post, size_t *budget) {
  if(!b || !path || !budget || !*budget) return;
  size_t len = 0;
  int err = 0;
  char *data = read_file_all(path, &len, &err);
  if(!data) return;
  size_t take = len > 32768 ? 32768 : len;
  if(take > *budget) take = *budget;
  bf(b, "%s%s%s\n", pre, path, post);
  ba(b, data, take);
  if(take && data[take - 1] != '\n') ba(b, "\n", 1);
  if(take < len) ba(b, "[truncated]\n", 12);
  *budget -= take;
  free(data);
}

static void append_agents_file(BUF *b, const char *dir, size_t *budget) {
  if(!b || !dir || !budget || !*budget) return;
  char *path = path_join(dir, "AGENTS.md");
  if(!path_exists(path)) {
    free(path);
    path = path_join(dir, "CLAUDE.md");
  }
  append_limited_file(b, path, "\n### ", "", budget);
  free(path);
}

static void append_context_block(BUF *b) {
  char cwd[4096] = "", os[256] = "unknown", date[64] = "";
  const char *shell = SH[0] ? SH : "bash";
  if(!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, ".");
  struct utsname un;
  if(!uname(&un)) snprintf(os, sizeof os, "%s %s (%s)", un.sysname, un.release, un.machine);
  time_t t = time(0);
  struct tm tmv;
  if(localtime_r(&t, &tmv)) strftime(date, sizeof date, "%Y-%m-%d", &tmv);
  char *root = find_git_root(cwd);
  bf(b, "\n## Environment\n- cwd: %s\n- OS: %s\n- shell: %s\n- date: %s\n- git root: %s\n",
     cwd, os, shell, date, root ? root : "none");

  size_t budget = 65536;
  char *gp = config_path("AGENTS.md");
  if(gp) {
    append_limited_file(b, gp, "\n## Global instructions (", ")", &budget);
    free(gp);
  }
  BUF ab; bg(&ab);
  if(root && !strncmp(cwd, root, strlen(root))) {
    const char *rel = cwd + strlen(root);
    while(*rel == '/') rel++;
    char *cur = xstrdup(root);
    append_agents_file(&ab, cur, &budget);
    const char *p = rel;
    while(*p) {
      const char *slash = strchr(p, '/');
      size_t n = slash ? (size_t)(slash - p) : strlen(p);
      char *comp = xstrndup(p, n);
      char *next = path_join(cur, comp);
      free(comp);
      free(cur);
      cur = next;
      append_agents_file(&ab, cur, &budget);
      if(!slash) break;
      p = slash + 1;
    }
    free(cur);
  } else {
    append_agents_file(&ab, cwd, &budget);
  }
  if(ab.n) {
    bs(b, "\n## Project instructions\n");
    ba(b, ab.p, ab.n);
  }
  bfree(&ab);
  free(root);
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
    "If the conversation was compacted, use the recall tool with a query or #index to read original messages and tool outputs.\n"
    "Prefer read/write/edit/grep/find/ls over shell equivalents for file work; use bash for commands, builds and tests.\n"
    "To inspect or configure Soloua itself, use `soloua -C schema` (keys, environment variables, defaults), "
    "`soloua -C show` (effective values and sources), `soloua -C path`, `soloua -C init`, or `/config` in the REPL; "
    "config-file edits apply on restart, while REPL commands such as /model apply immediately. "
    "Startup always begins a fresh session; use `/resume` or `soloua -r -p ...` to restore an old/current session explicitly.\n"
    "Use define_tool to grow your toolkit: turn a repeatable workflow into a custom LuaJIT tool. scope \"project\" (default) saves it in .soloua/tools.json at the git root (or cwd outside git); use scope \"global\" for reusable cross-project capabilities such as web search, saved in the user tools.json in the config dir. A tool becomes a normal tool in your tool list and in codemode's `tools.*`. Custom tools receive their arguments in global `args` and can call `tools.*`, `text()`, `return`, `print`/`console.*`, `api()`; they cannot call codemode or use store/load.\n"
    "Use codemode (LuaJIT) to batch tool calls, chain them, or filter large output instead of many separate tool calls. "
    "Scripts call `tools.<name>(args)` with one Lua table per call, synchronously, and only what they emit with `text()`, `return`, or `print`/`console.*` reaches you. "
    "`return api(\"...\")` shows tool declarations; `tools.bash(args)` resolves to a table with `output`, `truncated`, `full_output_path?`, `full_output_error?`, `exit_code`, `wall_time_seconds`, while the other tools resolve to text strings.\n"
    "Use `%s` (create it if missing) for all scratch files: logs, downloads, temp builds. "
    "Put permanent artifacts in the current working directory unless told otherwise. Write files with the write tool, not shell redirection, unless you need shell features.\n"
    "When writing code: two-space indent, no tabs (Makefiles excepted); no space between a keyword and `(` in C-like languages; fewest third-party dependencies; always test; no emojis; respect AGENTS.md.\n"
    "Reply in concise, human-formatted plain text, not Markdown.\n"
    "\n## codemode\n"
    "Write Lua 5.1 (LuaJIT) code, not Python, JavaScript, or Lua 5.2+/5.3/5.4. "
    "Lua 5.1 rules: use `bit.band/bor/bxor/bnot/lshift/rshift` (no `& | ~ << >>` operators); `/` only (no `//`); global `unpack(t, i, j)` (no `table.unpack`); no `goto`, `table.move`, `math.type`, `utf8`, or `string.pack`; tables are 1-based (`#t`, `ipairs`, `t[1]`); `nil`/`true`/`false` (not `None`/`True`/`False`/`null`); concat with `..` (not `+`); inequality is `~=` (not `!=`); call methods with `:` and format with `string.format`.\n"
    "LuaJIT scripts can call every tool in your tool list except `codemode` through `tools.<name>(args)` (including `define_tool` and custom tools).\n"
    "Globals: `text(value)`, `print(...)`, `console.log/info/warn/error/debug(...)`, `exit()`, `store(key, value)`/`load(key)` across calls, `api(...)`, `ALL_TOOLS`, `searchTools(query, opts)`, `describeTool(name)`, `describeNamespace(name)`.\n"
    "Optional first line: `-- @options: {\"max_output_tokens\": 10000, \"timeout_ms\": 60000}`. The timeout is a hard deadline enforced by killing the forked LuaJIT worker; omit it for no deadline (Ctrl-C still interrupts). The sandbox has no io, os, package, require, debug, ffi or jit.",
    TMP ? TMP : "/tmp/soloua");
  append_context_block(&b);
  if(NSKILL) {
    bs(&b, "\n## Skills\nAvailable skills (read SKILL.md with the read tool when a task matches; only load one when needed; invoke directly with /<name>):\n");
    for(int i = 0; i < NSKILL; i++)
      bf(&b, "- %s: %s (%s)\n", SKILLS[i].name, SKILLS[i].desc, SKILLS[i].path);
  }
  if(mcp_tool_count() > 0)
    bf(&b, "\n## MCP tools\n%d external MCP tool(s) are available as mcp__<server>__<tool> in your tool list and via codemode tools.*.\n",
       mcp_tool_count());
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

static void gen_session_id(char *out, size_t n) {
  unsigned char b[16];
  size_t got = 0;
  FILE *f = fopen("/dev/urandom", "rb");
  if(f) {
    got = fread(b, 1, sizeof b, f);
    fclose(f);
  }
  if(got != sizeof b) {
    unsigned long long seed = (unsigned long long)time(0) ^ ((unsigned long long)getpid() << 16);
    for(size_t i = 0; i < sizeof b; i++) {
      seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
      b[i] = (unsigned char)(seed >> 33);
    }
  }
  b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
  b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
  snprintf(out, n,
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
           b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void ensure_session_id(int force) {
  if(!SSN) return;
  const char *cur = GS(SSN, "session_id");
  if(!force && cur && *cur) return;
  char id[37];
  gen_session_id(id, sizeof id);
  A(SSN, "session_id", S(id));
}

static void create_session(void) {
  json_object *ms;
  if(SSN) json_object_put(SSN);
  SSN = json_object_new_object();
  A(SSN, "model", S(MOD));
  A(SSN, "reasoning_effort", S(RSN));
  A(SSN, "temperature", D(TEMP));
  A(SSN, "stream", B(STREAM));
  A(SSN, "tool_choice", S("auto"));
  A(SSN, "tools", tool_build_schema());
  A(SSN, "codemode_store", json_object_new_object());
  ensure_session_id(1);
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
  if((s = GS(SSN, "model")) && *s && (!MOD || strcmp(MOD, s))) {
    setstr(&MOD, s);
    CFG_SRC[CK_MODEL] = CFG_SRC_SESSION;
  }
  if((s = GS(SSN, "reasoning_effort")) && *s && (!RSN || strcmp(RSN, s))) {
    setstr(&RSN, s);
    CFG_SRC[CK_REASONING] = CFG_SRC_SESSION;
  }
  if(G(SSN, "temperature")) {
    double t = GD(SSN, "temperature", TEMP);
    if(t != TEMP) { TEMP = t; CFG_SRC[CK_TEMPERATURE] = CFG_SRC_SESSION; }
  }
}

/* ------------------------------------------------------------------------- */
/* Tool calls in the agent loop                                              */

static void print_reasoning(const char *rs) {
  if(!rs || !*rs) return;
  if(VERBOSE) {
    printf("\n%s--- reasoning start ---%s\n%s%s%s\n%s--- reasoning end ---%s\n\n",
           CLR ? GRY : "", CLR ? OF : "", CLR ? GRY : "", rs, CLR ? OF : "", CLR ? GRY : "", CLR ? OF : "");
    fflush(stdout);
    return;
  }
  status_add_reasoning(rs);
}

static void print_tool_preview(const char *name, json_object *args) {
  char prev[300];
  if(!name) return;
  if(!VERBOSE) {
    status_add_tool(name);
    return;
  }
  if(!strcmp(name, "bash")) {
    const char *cmd = GS(args, "command");
    if(cmd) {
      oneline(prev, sizeof prev, cmd, sizeof prev - 1);
      printf("%s--- bash: %s%s\n", CLR ? YEL : "", prev, CLR ? OF : "");
    } else printf("%s--- bash%s\n", CLR ? YEL : "", CLR ? OF : "");
  } else if(!strcmp(name, "codemode")) {
    const char *code = GS(args, "code");
    oneline(prev, sizeof prev, code ? code : "", sizeof prev - 1);
    printf("%s--- codemode: %s (%zu chars Lua)%s\n", CLR ? YEL : "", prev, code ? strlen(code) : 0, CLR ? OF : "");
  } else {
    json_object *clone = json_object_get(args);
    const char *js = clone ? json_object_to_json_string_ext(clone, JSON_C_TO_STRING_PLAIN) : "";
    oneline(prev, sizeof prev, js, 260);
    printf("%s--- %s: %s%s\n", CLR ? YEL : "", name, prev, CLR ? OF : "");
    if(clone) json_object_put(clone);
  }
  fflush(stdout);
}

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
      /* Display one compact line for the user: toolname: command/arguments. */
      print_tool_preview(name, args);
      tool_execute(name, args, &res, 0, 0);
      if(res.dispatched) ran++;
      out_text = xstrdup(res.text ? res.text : "");
      if(res.is_error) {
        char prev[300];
        if(!VERBOSE) status_commit();
        oneline(prev, sizeof prev, out_text, 260);
        printf("%s--- %s error: %s%s\n", CLR ? GRY : "", name ? name : "tool", prev, CLR ? OF : "");
        fflush(stdout);
      }
    }
    if(args) json_object_put(args);
    if(ms) {
      json_object *tm = json_object_new_object();
      A(tm, "role", S("tool"));
      A(tm, "tool_call_id", S(id ? id : ""));
      A(tm, "content", S(out_text ? out_text : ""));
      if(res.images && json_object_get_type(res.images) == json_type_array &&
         json_object_array_length(res.images) > 0)
        A(tm, "images", json_object_get(res.images));
      json_object_array_add(ms, tm);
      session_save();
    }
    toolres_free(&res);
    free(out_text);
    if(IN) {
      IN = 0;
      if(!VERBOSE) status_commit();
      puts("interrupted");
      *ran_out = ran;
      return 130;
    }
  }
  *ran_out = ran;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Agent loop                                                                */

static void turn_end(double t0, int reqs, long long pt, long long ct, long long tt, const char *model) {
  char tag[160] = "", dur[32] = "", toks[32] = "", ptoks[32] = "", ctoks[32] = "";
  fmt_duration(dur, sizeof dur, now_mono() - t0);
  if(model && *model) snprintf(tag, sizeof tag, "[%s] ", model);
  if(reqs) {
    fmt_compact(toks, sizeof toks, tt);
    fmt_compact(ptoks, sizeof ptoks, pt);
    fmt_compact(ctoks, sizeof ctoks, ct);
    printf("%s--- %sturn: %s, %d reqs, tokens: %s (prompt %s, completion %s)%s\n",
           CLR ? GRY : "", tag, dur, reqs, toks, ptoks, ctoks, CLR ? OF : "");
  } else printf("%s--- %sturn: %s%s\n", CLR ? GRY : "", tag, dur, CLR ? OF : "");
  fflush(stdout);
}

static int ask(const char *in) {
  double t0 = now_mono();
  int treq = 0, dead_rounds = 0, rc = 0;
  long long tpt = 0, tct = 0, ttt = 0;
  char model[128] = "";
  char *last_reply = 0;
  json_object *ms = G(SSN, "messages");
  if(!ms) return 1;
  char *hooked = plugin_user_prompt_hook(in);
  json_object *um = json_object_new_object();
  A(um, "role", S("user"));
  A(um, "content", S(hooked ? hooked : ""));
  free(hooked);
  json_object_array_add(ms, um);
  session_save();
  for(;;) {
    IN = 0;
    if(VERBOSE) {
      printf("%s%s...requesting...%s", CLR ? BLD : "", CLR ? GRY : "", CLR ? OF : "");
      fflush(stdout);
    }
    tuck_maybe_compact();
    int live = 0;
    char *body = request_body();
    json_object *d = hq_chat(body, &live);
    free(body);
    const char *raw = d ? GS(d, "content") : 0;
    json_object *p = d ? G(d, "parsed") : 0;
    if(p) json_object_get(p);
    else if(raw) p = json_tokener_parse(raw);
    json_object *m = 0;
    json_object *ch = p ? G(p, "choices") : 0;
    if(ch && json_object_get_type(ch) == json_type_array && json_object_array_length(ch))
      m = G(json_object_array_get_idx(ch, 0), "message");
    if(VERBOSE && !live) {
      printf("%s", ER);
      fflush(stdout);
    }
    if(IN) {
      if(!VERBOSE) status_commit();
      puts("interrupted");
      rc = 130;
    } else if(!d || !GB(d, "success", 0)) {
      if(!VERBOSE) status_commit();
      provider_check(d, "POST", "/chat/completions");
      rc = 1;
    } else if(!p || json_object_get_type(p) != json_type_object || !m || json_object_get_type(m) != json_type_object) {
      if(!VERBOSE) status_commit();
      provider_error_msg("POST", "/chat/completions", "invalid response", raw);
      rc = 1;
    }
    if(rc) {
      if(p) json_object_put(p);
      if(d) json_object_put(d);
      break;
    }
    json_object *u = G(p, "usage");
    if(u && json_object_get_type(u) == json_type_object) {
      long long q = jll(u, "prompt_tokens"), c = jll(u, "completion_tokens"), t = jll(u, "total_tokens");
      record_usage(u);
      treq++; tpt += q; tct += c; ttt += t ? t : q + c;
    }
    const char *rs = GS(m, "reasoning");
    if(!rs) rs = GS(m, "reasoning_content");
    const char *co = GS(m, "content");
    if(live) {
      if(co && *co) setstr(&last_reply, co);
    } else {
      print_reasoning(rs);
      if(co && *co) {
        if(!VERBOSE) status_commit();
        setstr(&last_reply, co);
        printf("%s", co);
        if(co[strlen(co) - 1] != '\n') puts("");
      }
    }
    json_object *tc = G(m, "tool_calls");
    json_object *am = json_object_new_object();
    A(am, "role", S("assistant"));
    if(co) A(am, "content", S(co));
    if(rs) A(am, "reasoning", S(rs));
    const char *rc2 = GS(m, "reasoning_content");
    if(rc2) A(am, "reasoning_content", S(rc2));
    if(tc && json_object_get_type(tc) == json_type_array) A(am, "tool_calls", json_object_get(tc));
    json_object_array_add(ms, am);
    session_save();
    if(tc && json_object_get_type(tc) == json_type_array && json_object_array_length(tc) > 0) {
      int ran = 0;
      rc = execute_tool_calls(tc, &ran);
      json_object_put(p);
      json_object_put(d);
      if(rc) break;
      if(ran > 0) dead_rounds = 0;
      else if(++dead_rounds >= 3) {
        if(!VERBOSE) status_commit();
        puts("no valid tool call in three consecutive rounds, stopping the turn");
        rc = 1;
        break;
      }
      continue;
    }
    const char *mn = GS(p, "model");
    if(mn) snprintf(model, sizeof model, "%s", mn);
    json_object_put(p);
    json_object_put(d);
    break;
  }
  if(!VERBOSE) status_commit();
  turn_end(t0, treq, tpt, tct, ttt, model);
  plugin_turn_end_hook(rc == 0 ? "ok" : (rc == 130 ? "interrupted" : "error"),
                       last_reply ? last_reply : "",
                       (long long)((now_mono() - t0) * 1000.0));
  free(last_reply);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* REPL commands                                                             */

/* ------------------------------------------------------------------------- */
/* Command metadata: one table drives help, usage, greeting, completion and
   reserved names. Execution handlers live below next to the REPL dispatch.  */

typedef int (*CMDFN)(char *l);
typedef struct {
  const char *name;
  const char *args;
  const char *desc;
  unsigned flags;
  CMDFN fn;
} CMD;

#define CMD_HIDDEN 1u

static int cmd_help(char *l);
static int cmd_quit(char *l);
static int cmd_clear(char *l);
static int cmd_new(char *l);
static int cmd_resume(char *l);
static int cmd_fork(char *l);
static int cmd_export(char *l);
static int cmd_usage(char *l);
static int cmd_skills(char *l);
static int cmd_mcp(char *l);
static int cmd_plugins(char *l);
static int cmd_refresh(char *l);
static int cmd_compact(char *l);
static int cmd_context(char *l);
static int cmd_config(char *l);
static int cmd_models(char *l);
static int cmd_model(char *l);
static int cmd_reasoning(char *l);
static int cmd_verbose(char *l);
static int cmd_stream(char *l);
static int cmd_temperature(char *l);
static int cmd_name(char *l);
static int cmd_api_key(char *l);
static int cmd_endpoint(char *l);

static const CMD CMDS[] = {
  { "help", "", "this text", 0, cmd_help },
  { "quit", "", "exit", 0, cmd_quit },
  { "clear", "", "reset the conversation and store, keep system prompt and custom tools", 0, cmd_clear },
  { "new", "[name]", "start a fresh session (optional display name)", 0, cmd_new },
  { "resume", "[id|name]", "list sessions or resume one", 0, cmd_resume },
  { "fork", "[name]", "continue in a copy of the current session", 0, cmd_fork },
  { "export", "[path]", "export session as HTML (default), Markdown, or JSON", 0, cmd_export },
  { "usage", "", "show accumulated token usage for this session", 0, cmd_usage },
  { "skills", "", "list available Agent Skills", 0, cmd_skills },
  { "mcp", "", "list configured MCP servers and tools", 0, cmd_mcp },
  { "plugins", "[disable|enable <name>]", "list plugins, or disable/enable one at runtime", 0, cmd_plugins },
  { "refresh", "[tools|mcp|skills|plugins]", "reload runtime registries (default: all)", 0, cmd_refresh },
  { "compact", "", "compact older conversation history now (deterministic, no model call)", 0, cmd_compact },
  { "context", "", "show context window, budget, estimate and compaction state", 0, cmd_context },
  { "config", "[show|path|schema|init]", "show effective config or inspect schema/path/template", 0, cmd_config },
  { "models", "", "list models available at the endpoint", 0, cmd_models },
  { "model", "[id]", "show or switch the model for the rest of this session", 0, cmd_model },
  { "reasoning", "[level]", "show or set reasoning_effort (e.g. minimal, low, medium, high)", 0, cmd_reasoning },
  { "reasoning_effort", "[level]", "alias for /reasoning", CMD_HIDDEN, cmd_reasoning },
  { "verbose", "[on|off]", "toggle detailed reasoning and tool-call output", 0, cmd_verbose },
  { "stream", "[on|off]", "toggle SSE streaming responses", 0, cmd_stream },
  { "temperature", "[value]", "show or set the sampling temperature", 0, cmd_temperature },
  { "name", "[name]", "show or set the session display name", 0, cmd_name },
  { "api_key", "[key|null]", "show or set the key (null clears it)", 0, cmd_api_key },
  { "endpoint", "[url]", "show or set the API endpoint", 0, cmd_endpoint },
  { 0, 0, 0, 0, 0 }
};

static int cmd_count(void) {
  int n = 0;
  while(CMDS[n].name) n++;
  return n;
}

static int command_name_reserved(const char *name) {
  for(int i = 0; CMDS[i].name; i++)
    if(!strcmp(CMDS[i].name, name)) return 1;
  return 0;
}

static void command_left(const CMD *c, char *out, size_t n) {
  if(c->args && *c->args) snprintf(out, n, "/%s %s", c->name, c->args);
  else snprintf(out, n, "/%s", c->name);
}

static size_t command_rows_width(void) {
  size_t w = 4;
  for(int i = 0; CMDS[i].name; i++) {
    if(CMDS[i].flags & CMD_HIDDEN) continue;
    size_t l = 1 + strlen(CMDS[i].name) + (CMDS[i].args && *CMDS[i].args ? 1 + strlen(CMDS[i].args) : 0);
    if(l > w) w = l;
  }
  return w;
}

static void print_command_rows(void) {
  size_t w = command_rows_width();
  for(int i = 0; CMDS[i].name; i++) {
    if(CMDS[i].flags & CMD_HIDDEN) continue;
    char left[96];
    command_left(&CMDS[i], left, sizeof left);
    printf("  %-*s  %s\n", (int)w, left, CMDS[i].desc);
  }
  printf("  %-*s  %s\n", (int)w, "!cmd", "run a shell command directly, no agent");
}

static void print_help_text(void) {
  puts("Commands:");
  print_command_rows();
  puts("Anything not starting with / or ! is sent to the agent as a task.");
  puts("Use -p/--prompt to skip the REPL: ask once, then exit, for scripts and pipes.");
  if(NUCMD) {
    puts("\nCustom commands:");
    for(int i = 0; i < NUCMD; i++)
      printf("  /%-18s %s\n", UCMDS[i].name, UCMDS[i].desc);
  }
}

static void print_usage(void) {
  printf("Soloua %s: a minimal coding agent with a LuaJIT codemode.\n", SOLOUA_VERSION);
  puts("Usage: soloua [options]");
  puts("  -p, --prompt <text>  ask once and exit (non-interactive)");
  puts("  -r, --resume         resume the current .soloua_sess.json first");
  puts("  -c, --config <file>  use <file> as the config file");
  puts("  -C, --config-info <cmd>  config action: path, schema, show, or init");
  puts("  -h, --help           show this help and exit");
  puts("  -V, --version        show version and exit");
  puts("");
  puts("Without -p/--prompt Soloua starts the interactive REPL.");
  puts("Unexpected arguments and unknown options are errors.");
  puts("");
  puts("REPL commands:");
  print_command_rows();
  puts("Anything not starting with / or ! is sent to the agent as a task.");
  puts("");
  puts("Config file: -c/--config FILE, else $SOLOUA_CONFIG,");
  puts("  else $XDG_CONFIG_HOME/soloua/config, else $HOME/.config/soloua/config.");
  puts("Run `soloua -C schema` for all keys.");
  puts("See README.md and docs/config.md for details.");
}

static char *greeting_commands(void) {
  BUF b; bg(&b);
  bs(&b, "Commands:");
  for(int i = 0; CMDS[i].name; i++) {
    if(CMDS[i].flags & CMD_HIDDEN) continue;
    bf(&b, " /%s", CMDS[i].name);
  }
  return b.p ? b.p : xstrdup("Commands:");
}

static UCMD *find_user_command_n(const char *name, size_t n);

static char *command_generator(const char *text, int state) {
  static int idx;
  size_t n = strlen(text);
  int nb = cmd_count();
  if(!state) idx = 0;
  for(; idx < nb + NUCMD + NSKILL; idx++) {
    char tmp[96];
    const char *c;
    if(idx < nb) {
      if(CMDS[idx].flags & CMD_HIDDEN) continue;
      snprintf(tmp, sizeof tmp, "/%s", CMDS[idx].name);
      c = tmp;
    } else if(idx < nb + NUCMD) {
      snprintf(tmp, sizeof tmp, "/%s", UCMDS[idx - nb].name);
      c = tmp;
    } else {
      SKILL *sk = &SKILLS[idx - nb - NUCMD];
      if(command_name_reserved(sk->name) || find_user_command_n(sk->name, strlen(sk->name))) continue;
      snprintf(tmp, sizeof tmp, "/%s", sk->name);
      c = tmp;
    }
    if(!strncmp(c, text, n)) { idx++; return xstrdup(c); }
  }
  return 0;
}

static int ucmd_cmp(const void *a, const void *b) {
  return strcmp(((const UCMD *)a)->name, ((const UCMD *)b)->name);
}

typedef struct {
  char *name;
  char *desc;
  const char *body;
  size_t blen;
} META;

static char *meta_trim(const char *s, size_t n, int unquote) {
  while(n && (s[0] == ' ' || s[0] == '\t' || s[0] == '\r' || s[0] == '\n')) { s++; n--; }
  while(n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
  if(unquote && n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) { s++; n -= 2; }
  return xstrndup(s, n);
}

static char *meta_body_desc(const char *body, size_t blen, int strip_hash) {
  const char *p = body, *end = body + blen;
  while(p < end) {
    const char *ln = memchr(p, '\n', (size_t)(end - p));
    size_t ll = ln ? (size_t)(ln - p) : (size_t)(end - p);
    while(ll && (p[ll - 1] == '\r' || p[ll - 1] == ' ' || p[ll - 1] == '\t')) ll--;
    size_t st = 0;
    while(st < ll && isspace((unsigned char)p[st])) st++;
    if(strip_hash && st < ll && p[st] == '#') {
      st++;
      while(st < ll && isspace((unsigned char)p[st])) st++;
    }
    if(ll > st) {
      size_t take = ll - st;
      if(take > 200) take = 200;
      return xstrndup(p + st, take);
    }
    if(!ln) break;
    p = ln + 1;
  }
  return 0;
}

static void parse_meta(const char *data, size_t len, int for_skill, META *m) {
  memset(m, 0, sizeof *m);
  m->body = data;
  m->blen = len;
  if(len >= 3 && !strncmp(data, "---", 3) && (len == 3 || data[3] == '\n' || data[3] == '\r')) {
    const char *nl = memchr(data, '\n', len);
    if(nl) {
      const char *p = nl + 1, *end = data + len;
      while(p < end) {
        const char *ln = memchr(p, '\n', (size_t)(end - p));
        size_t ll = ln ? (size_t)(ln - p) : (size_t)(end - p);
        size_t l2 = ll;
        if(l2 && p[l2 - 1] == '\r') l2--;
        if(l2 == 3 && !strncmp(p, "---", 3)) {
          m->body = ln ? ln + 1 : end;
          m->blen = (size_t)(end - m->body);
          break;
        }
        if(for_skill && ll >= 5 && !strncmp(p, "name:", 5)) {
          free(m->name);
          m->name = meta_trim(p + 5, l2 > 5 ? l2 - 5 : 0, 1);
        } else if(ll >= 12 && !strncmp(p, "description:", 12)) {
          free(m->desc);
          m->desc = meta_trim(p + 12, l2 > 12 ? l2 - 12 : 0, for_skill);
        }
        if(!ln) break;
        p = ln + 1;
      }
    }
  }
  if(!m->desc || (for_skill && !*m->desc)) {
    free(m->desc);
    m->desc = meta_body_desc(m->body, m->blen, for_skill);
  }
  if(!m->desc) m->desc = xstrdup("");
}

static void load_command_file(const char *path, const char *name) {
  size_t len = 0;
  int err = 0;
  char *data = read_file_all(path, &len, &err);
  if(!data) return;
  if(!len) { free(data); return; }
  META m;
  parse_meta(data, len, 0, &m);
  size_t blen = m.blen > 65536 ? 65536 : m.blen;
  char *bodydup = xstrndup(m.body, blen);
  for(int i = 0; i < NUCMD; i++) {
    if(!strcmp(UCMDS[i].name, name)) {
      free(UCMDS[i].desc);
      free(UCMDS[i].body);
      UCMDS[i].desc = m.desc;
      UCMDS[i].body = bodydup;
      free(data);
      return;
    }
  }
  if(NUCMD == CUCMD) {
    CUCMD = CUCMD ? CUCMD * 2 : 8;
    UCMDS = xrealloc(UCMDS, (size_t)CUCMD * sizeof *UCMDS);
  }
  UCMDS[NUCMD].name = xstrdup(name);
  UCMDS[NUCMD].desc = m.desc;
  UCMDS[NUCMD].body = bodydup;
  NUCMD++;
  free(data);
}

static void load_commands_from_dir(const char *dir) {
  if(!dir || !*dir) return;
  DIR *d = opendir(dir);
  if(!d) return;
  struct dirent *e;
  while((e = readdir(d))) {
    size_t n = strlen(e->d_name);
    if(n < 4 || strcmp(e->d_name + n - 3, ".md")) continue;
    char *name = xstrndup(e->d_name, n - 3);
    if(!*name || strlen(name) > 63) { free(name); continue; }
    int ok = 1;
    for(char *q = name; *q; q++)
      if(!isalnum((unsigned char)*q) && *q != '_' && *q != '-') { ok = 0; break; }
    if(!ok || command_name_reserved(name)) { free(name); continue; }
    char *path = path_join(dir, e->d_name);
    struct stat st;
    if(!stat(path, &st) && S_ISREG(st.st_mode)) load_command_file(path, name);
    free(path);
    free(name);
  }
  closedir(d);
}

typedef void (*DIR_LOADER)(const char *dir);

static void load_from_subdir(const char *base, const char *sub, DIR_LOADER fn) {
  if(!base || !*base) return;
  char *d = path_join(base, sub);
  fn(d);
  free(d);
}

static void load_user_commands(void) {
  char *cdir = config_dir();
  if(cdir) {
    load_from_subdir(cdir, "commands", load_commands_from_dir);
    free(cdir);
  }
  char cwd[4096];
  if(getcwd(cwd, sizeof cwd)) {
    char *root = find_git_root(cwd);
    if(root && strcmp(root, cwd))
      load_from_subdir(root, ".soloua/commands", load_commands_from_dir);
    free(root);
    load_from_subdir(cwd, ".soloua/commands", load_commands_from_dir);
  }
  if(NUCMD > 1) qsort(UCMDS, (size_t)NUCMD, sizeof *UCMDS, ucmd_cmp);
}

static UCMD *find_user_command_n(const char *name, size_t n) {
  for(int i = 0; i < NUCMD; i++)
    if(strlen(UCMDS[i].name) == n && !strncmp(UCMDS[i].name, name, n)) return &UCMDS[i];
  return 0;
}

static void free_user_commands(void) {
  for(int i = 0; i < NUCMD; i++) {
    free(UCMDS[i].name);
    free(UCMDS[i].desc);
    free(UCMDS[i].body);
  }
  free(UCMDS);
  UCMDS = 0;
  NUCMD = CUCMD = 0;
}

/* ------------------------------------------------------------------------- */
/* Skills (Agent Skills SKILL.md discovery)                                  */

static int skill_cmp(const void *a, const void *b) {
  return strcmp(((const SKILL *)a)->name, ((const SKILL *)b)->name);
}

static void load_skill_file(const char *path, const char *dir_name) {
  size_t len = 0;
  int err = 0;
  char *data = read_file_all(path, &len, &err);
  if(!data || !len) { free(data); return; }
  META m;
  parse_meta(data, len, 1, &m);
  char *name = m.name;
  if(!name || !*name) { free(name); name = xstrdup(dir_name); }
  char *desc = m.desc;
  // Replace an existing skill with the same name (project overrides user).
  int found = -1;
  for(int i = 0; i < NSKILL; i++) if(!strcmp(SKILLS[i].name, name)) { found = i; break; }
  if(found < 0) {
    if(NSKILL == CSKILL) { CSKILL = CSKILL ? CSKILL * 2 : 8; SKILLS = xrealloc(SKILLS, (size_t)CSKILL * sizeof *SKILLS); }
    found = NSKILL++;
    SKILLS[found].name = 0;
    SKILLS[found].desc = 0;
    SKILLS[found].path = 0;
  } else {
    free(SKILLS[found].name);
    free(SKILLS[found].desc);
    free(SKILLS[found].path);
  }
  SKILLS[found].name = name;
  SKILLS[found].desc = desc;
  SKILLS[found].path = xstrdup(path);
  free(data);
}

static void load_skills_from_dir(const char *dir) {
  if(!dir || !*dir) return;
  DIR *d = opendir(dir);
  if(!d) return;
  struct dirent *e;
  while((e = readdir(d))) {
    if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    char *sub = path_join(dir, e->d_name);
    if(path_is_dir(sub)) {
      char *sp = path_join(sub, "SKILL.md");
      if(path_exists(sp)) load_skill_file(sp, e->d_name);
      free(sp);
    }
    free(sub);
  }
  closedir(d);
}

static void load_skills(void) {
  char *cdir = config_dir();
  if(cdir) {
    load_from_subdir(cdir, "skills", load_skills_from_dir);
    free(cdir);
  }
  char cwd[4096];
  if(getcwd(cwd, sizeof cwd)) {
    char *root = find_git_root(cwd);
    if(root && strcmp(root, cwd)) {
      load_from_subdir(root, ".agents/skills", load_skills_from_dir);
      load_from_subdir(root, ".soloua/skills", load_skills_from_dir);
    }
    free(root);
    load_from_subdir(cwd, ".agents/skills", load_skills_from_dir);
    load_from_subdir(cwd, ".soloua/skills", load_skills_from_dir);
  }
  if(NSKILL > 1) qsort(SKILLS, (size_t)NSKILL, sizeof *SKILLS, skill_cmp);
}

static SKILL *find_skill_n(const char *name, size_t n) {
  for(int i = 0; i < NSKILL; i++)
    if(strlen(SKILLS[i].name) == n && !strncmp(SKILLS[i].name, name, n)) return &SKILLS[i];
  return 0;
}

static void list_skills(void) {
  if(!NSKILL) { puts("(no skills)"); return; }
  for(int i = 0; i < NSKILL; i++)
    printf("%s\t%s\t%s\n", SKILLS[i].name, SKILLS[i].desc, SKILLS[i].path);
}

static void free_skills(void) {
  for(int i = 0; i < NSKILL; i++) {
    free(SKILLS[i].name);
    free(SKILLS[i].desc);
    free(SKILLS[i].path);
  }
  free(SKILLS);
  SKILLS = 0;
  NSKILL = CSKILL = 0;
}

/* ------------------------------------------------------------------------- */
/* Session commands and usage                                                */

static long long jll(json_object *o, const char *k) {
  json_object *v = G(o, k);
  if(!v) return 0;
  if(json_object_get_type(v) == json_type_int) return (long long)json_object_get_int64(v);
  if(json_object_get_type(v) == json_type_double) return (long long)json_object_get_double(v);
  return 0;
}

static void record_usage(json_object *u) {
  if(!SSN || !u || json_object_get_type(u) != json_type_object) return;
  json_object *us = G(SSN, "usage");
  if(!us || json_object_get_type(us) != json_type_object) {
    us = json_object_new_object();
    A(SSN, "usage", us);
  }
  long long pt = jll(u, "prompt_tokens"), ct = jll(u, "completion_tokens"), tt = jll(u, "total_tokens");
  if(!tt) tt = pt + ct;
  long long cached = 0;
  json_object *det = G(u, "prompt_tokens_details");
  if(det && json_object_get_type(det) == json_type_object) cached = jll(det, "cached_tokens");
  if(!cached) cached = jll(u, "cached_tokens");
  A(us, "requests", json_object_new_int64(jll(us, "requests") + 1));
  A(us, "prompt_tokens", json_object_new_int64(jll(us, "prompt_tokens") + pt));
  A(us, "completion_tokens", json_object_new_int64(jll(us, "completion_tokens") + ct));
  A(us, "total_tokens", json_object_new_int64(jll(us, "total_tokens") + tt));
  A(us, "cached_tokens", json_object_new_int64(jll(us, "cached_tokens") + cached));
  session_save();
}

static void usage_info(void) {
  json_object *us = G(SSN, "usage");
  if(!us || json_object_get_type(us) != json_type_object) {
    puts("usage: no requests yet");
    return;
  }
  printf("requests = %lld\n", jll(us, "requests"));
  printf("prompt_tokens = %lld\n", jll(us, "prompt_tokens"));
  printf("completion_tokens = %lld\n", jll(us, "completion_tokens"));
  printf("total_tokens = %lld\n", jll(us, "total_tokens"));
  printf("cached_tokens = %lld\n", jll(us, "cached_tokens"));
}

static void sync_session_defaults(void) {
  if(!SSN) return;
  tuck_init();
  if(!G(SSN, "codemode_store") || json_object_get_type(G(SSN, "codemode_store")) != json_type_object)
    A(SSN, "codemode_store", json_object_new_object());
  tool_custom_load_layers();
  A(SSN, "tools", tool_build_schema());
  A(SSN, "stream", B(STREAM));
  A(SSN, "tool_choice", S("auto"));
  refresh_system_message();
  session_save();
}

static void reset_current_session(const char *name) {
  json_object *ms = G(SSN, "messages");
  json_object *nm = json_object_new_array();
  if(ms && json_object_get_type(ms) == json_type_array && json_object_array_length(ms))
    json_object_array_add(nm, json_object_get(json_object_array_get_idx(ms, 0)));
  else
    json_object_array_add(nm, make_system_message());
  A(SSN, "messages", nm);
  A(SSN, "codemode_store", json_object_new_object());
  json_object_object_del(SSN, "compaction");
  json_object_object_del(SSN, "usage");
  if(name && *name) A(SSN, "name", S(name));
  else json_object_object_del(SSN, "name");
  ensure_session_id(1);
  A(SSN, "tools", tool_build_schema());
  refresh_system_message();
  session_save();
}

typedef struct { char *file; time_t mtime; } SESS_ROW;

static int session_json_name(const char *name, size_t *stem_len) {
  size_t l = strlen(name);
  if(l < 6 || strcmp(name + l - 5, ".json")) return 0;
  if(stem_len) *stem_len = l - 5;
  return 1;
}

static int sess_row_cmp(const void *a, const void *b) {
  const SESS_ROW *x = a, *y = b;
  if(x->mtime != y->mtime) return x->mtime < y->mtime ? 1 : -1;
  return strcmp(x->file, y->file);
}

static void session_first_prompt(json_object *o, char *out, size_t n) {
  out[0] = 0;
  json_object *ms = G(o, "messages");
  if(!ms || json_object_get_type(ms) != json_type_array) return;
  const char *text = 0;
  for(size_t i = 0; i < json_object_array_length(ms) && !text; i++) {
    json_object *m = json_object_array_get_idx(ms, (int)i);
    if(!m || json_object_get_type(m) != json_type_object) continue;
    const char *role = GS(m, "role");
    const char *content = GS(m, "content");
    if(role && content && *content && !strcmp(role, "user")) text = content;
  }
  if(!text) return;
  size_t max = n > 4 ? n - 4 : 0, len = strlen(text), take = len < max ? len : max;
  if(len > take)
    while(take > 0 && ((unsigned char)text[take] & 0xC0) == 0x80) take--;
  if(take) oneline(out, n, text, take);
  if(len > take && max) strcat(out, "...");
}

static void list_sessions(void) {
  if(!SDIR) { puts("(no sessions)"); return; }
  DIR *d = opendir(SDIR);
  if(!d) { puts("(no sessions)"); return; }
  SESS_ROW *rows = 0;
  int n = 0, c = 0;
  struct dirent *e;
  while((e = readdir(d))) {
    if(!session_json_name(e->d_name, 0)) continue;
    if(n == c) { c = c ? c * 2 : 16; rows = xrealloc(rows, (size_t)c * sizeof *rows); }
    char *path = path_join(SDIR, e->d_name);
    struct stat st;
    time_t mt = path && stat(path, &st) == 0 ? st.st_mtime : 0;
    free(path);
    rows[n].file = xstrdup(e->d_name);
    rows[n].mtime = mt;
    n++;
  }
  closedir(d);
  if(n > 1) qsort(rows, (size_t)n, sizeof *rows, sess_row_cmp);
  int shown = 0;
  for(int i = 0; i < n; i++) {
    char *path = path_join(SDIR, rows[i].file);
    json_object *o = read_json_object_file(path);
    if(o) {
      json_object *ms = G(o, "messages");
      if(ms && json_object_get_type(ms) == json_type_array && session_has_conversation(o)) {
        char date[32] = "-";
        struct tm tmv;
        if(rows[i].mtime && localtime_r(&rows[i].mtime, &tmv))
          strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tmv);
        char summary[96];
        session_first_prompt(o, summary, sizeof summary);
        const char *sid = GS(o, "session_id");
        const char *nm = GS(o, "name");
        char *tmp = 0;
        if(!sid || !*sid) {
          size_t bl = strlen(rows[i].file);
          tmp = xstrndup(rows[i].file, bl - 5);
          sid = tmp;
        }
        printf("%s\t%s\t%s\t%d messages\t%s\n", date, sid,
               (nm && *nm) ? nm : "-", (int)json_object_array_length(ms),
               *summary ? summary : "-");
        free(tmp);
        shown++;
      }
      json_object_put(o);
    }
    free(path);
    free(rows[i].file);
  }
  free(rows);
  if(!shown) puts("(no sessions)");
}

static char *find_session_file(const char *arg) {
  if(!SDIR || !arg || !*arg) return 0;
  DIR *d = opendir(SDIR);
  if(!d) return 0;
  struct dirent *e;
  char *found = 0;
  size_t al = strlen(arg);
  while(!found && (e = readdir(d))) {
    size_t stem = 0;
    if(!session_json_name(e->d_name, &stem)) continue;
    char *base = xstrndup(e->d_name, stem);
    char *path = path_join(SDIR, e->d_name);
    int match = !strcmp(base, arg);
    if(!match) {
      json_object *o = read_json_object_file(path);
      if(o) {
        const char *sid = GS(o, "session_id");
        const char *nm = GS(o, "name");
        if(nm && !strcmp(nm, arg)) match = 1;
        if(!match && sid && !strcmp(sid, arg)) match = 1;
        if(!match && sid && al >= 4 && !strncmp(sid, arg, al)) match = 1;
        json_object_put(o);
      }
    }
    if(match) found = path;
    else free(path);
    free(base);
  }
  closedir(d);
  return found;
}

static int resume_session(const char *arg) {
  char *path = find_session_file(arg);
  if(!path) return 0;
  session_save();
  int ok = session_load_file(path);
  free(path);
  if(!ok) return 0;
  ensure_session_id(0);
  sync_globals_from_session();
  sync_session_defaults();
  return 1;
}

static void print_tail_block(FILE *f, const char *label, const char *text, int max_lines, size_t max_chars) {
  if(!text || !*text) return;
  size_t len = strlen(text);
  while(len && (text[len - 1] == '\n' || text[len - 1] == '\r')) len--;
  if(!len) return;
  size_t start = len;
  int lines = 0;
  while(start > 0 && lines < max_lines) {
    size_t e = start;
    while(e > 0 && (text[e - 1] == '\n' || text[e - 1] == '\r')) e--;
    if(e == 0) { start = 0; break; }
    size_t p = e;
    while(p > 0 && text[p - 1] != '\n') p--;
    start = p;
    lines++;
  }
  if(len - start > max_chars) start = len - max_chars;
  fprintf(f, "%s:\n", label);
  if(start > 0) fputs("...\n", f);
  fwrite(text + start, 1, len - start, f);
  fputc('\n', f);
}

static void print_resume_summary(FILE *f) {
  const char *sid = GS(SSN, "session_id");
  const char *name = GS(SSN, "name");
  if(name && *name) fprintf(f, "session: %s (%s)\n", sid ? sid : "", name);
  else fprintf(f, "session: %s\n", sid ? sid : "");
  json_object *ms = G(SSN, "messages");
  const char *last_user = 0, *last_assistant = 0;
  if(ms && json_object_get_type(ms) == json_type_array) {
    for(size_t i = 0; i < json_object_array_length(ms); i++) {
      json_object *m = json_object_array_get_idx(ms, (int)i);
      if(!m || json_object_get_type(m) != json_type_object) continue;
      const char *role = GS(m, "role");
      const char *content = GS(m, "content");
      if(!role || !content || !*content) continue;
      if(!strcmp(role, "user")) last_user = content;
      else if(!strcmp(role, "assistant")) last_assistant = content;
    }
  }
  if(!last_user && !last_assistant) {
    fputs("(no conversation yet)\n", f);
    return;
  }
  if(last_user) print_tail_block(f, "last user", last_user, 3, 800);
  if(last_assistant) print_tail_block(f, "last assistant", last_assistant, 5, 1200);
}

static void fork_session(const char *name) {
  session_save();
  ensure_session_id(1);
  if(name && *name) A(SSN, "name", S(name));
  session_save();
}

static void html_escape_append(BUF *b, const char *s) {
  if(!s) return;
  for(; *s; s++) {
    switch(*s) {
      case '&': bs(b, "&amp;"); break;
      case '<': bs(b, "&lt;"); break;
      case '>': bs(b, "&gt;"); break;
      case '"': bs(b, "&quot;"); break;
      default: ba(b, s, 1); break;
    }
  }
}

static void export_block(BUF *b, int html, const char *title, const char *text) {
  if(!text) return;
  if(html) {
    bs(b, "<h2>");
    html_escape_append(b, title ? title : "");
    bs(b, "</h2><pre>");
    html_escape_append(b, text);
    bs(b, "</pre>\n");
  } else {
    bf(b, "## %s\n\n", title ? title : "");
    bs(b, text);
    if(*text && text[strlen(text) - 1] != '\n') ba(b, "\n", 1);
    ba(b, "\n", 1);
  }
}

static int export_session(const char *path) {
  if(!SSN || !path || !*path) return -1;
  const char *dot = strrchr(path, '.');
  int isjson = dot && !strcasecmp(dot, ".json");
  int ismd = dot && !strcasecmp(dot, ".md");
  BUF b; bg(&b);
  if(isjson) {
    const char *j = json_object_to_json_string_ext(SSN, JSON_C_TO_STRING_PRETTY);
    bs(&b, j ? j : "{}");
    ba(&b, "\n", 1);
  } else {
    int html = !ismd;
    const char *sid = GS(SSN, "session_id");
    const char *name = GS(SSN, "name");
    const char *model = GS(SSN, "model");
    time_t t = time(0);
    struct tm tmv;
    char date[64] = "";
    if(localtime_r(&t, &tmv)) strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S", &tmv);
    if(html) {
      bs(&b, "<!doctype html>\n<html><head><meta charset=\"utf-8\"><title>Soloua session</title>"
             "<style>body{font-family:system-ui,sans-serif;max-width:900px;margin:2em auto;padding:0 1em;}"
             "pre{white-space:pre-wrap;background:#f6f6f6;padding:.7em;border-radius:6px;}"
             "h2{margin-top:1.5em;}</style></head><body>\n<h1>Soloua session</h1>\n<ul>\n");
      bs(&b, "<li>session_id: "); html_escape_append(&b, sid ? sid : ""); bs(&b, "</li>\n");
      bs(&b, "<li>name: "); html_escape_append(&b, name ? name : "-"); bs(&b, "</li>\n");
      bs(&b, "<li>model: "); html_escape_append(&b, model ? model : "-"); bs(&b, "</li>\n");
      bs(&b, "<li>exported: "); html_escape_append(&b, date); bs(&b, "</li>\n</ul>\n");
    } else {
      bf(&b, "# Soloua session\n\n- session_id: %s\n- name: %s\n- model: %s\n- exported: %s\n\n",
         sid ? sid : "", name ? name : "-", model ? model : "-", date);
    }
    json_object *ms = G(SSN, "messages");
    if(ms && json_object_get_type(ms) == json_type_array) {
      for(size_t i = 0; i < json_object_array_length(ms); i++) {
        json_object *m = json_object_array_get_idx(ms, (int)i);
        if(!m || json_object_get_type(m) != json_type_object) continue;
        const char *role = GS(m, "role");
        const char *content = GS(m, "content");
        const char *reasoning = GS(m, "reasoning");
        if(!reasoning) reasoning = GS(m, "reasoning_content");
        if(content && *content) export_block(&b, html, role ? role : "message", content);
        if(reasoning && *reasoning) export_block(&b, html, "reasoning", reasoning);
        json_object *tc = G(m, "tool_calls");
        if(tc && json_object_get_type(tc) == json_type_array) {
          const char *js = json_object_to_json_string_ext(tc, JSON_C_TO_STRING_PRETTY);
          export_block(&b, html, "tool_calls", js ? js : "");
        }
      }
    }
    if(html) bs(&b, "</body></html>\n");
  }
  int rc = write_file_all(path, b.p ? b.p : "", b.n, 1);
  bfree(&b);
  return rc == 0 ? 0 : -1;
}

/* Cached /models IDs, fetched once at REPL startup for /model <Tab>. */
static char **MODELS = 0;
static int NMODELS = 0;

static void free_models(void) {
  for(int i = 0; i < NMODELS; i++) free(MODELS[i]);
  free(MODELS);
  MODELS = 0;
  NMODELS = 0;
}

static void refresh_models(void) {
  json_object *r = provider_get("/models");
  if(!r) return;
  const char *s = GS(r, "content");
  json_object *d = s && *s ? json_tokener_parse(s) : 0;
  json_object *arr = d ? G(d, "data") : 0;
  if(arr && json_object_get_type(arr) == json_type_array) {
    size_t n = json_object_array_length(arr);
    free_models();
    MODELS = calloc(n ? n : 1, sizeof *MODELS);
    for(size_t i = 0; MODELS && i < n; i++) {
      const char *id = GS(json_object_array_get_idx(arr, (int)i), "id");
      if(id && *id) MODELS[NMODELS++] = xstrdup(id);
    }
  }
  if(d) json_object_put(d);
  json_object_put(r);
}

static char *model_generator(const char *text, int state) {
  static int idx;
  size_t n = strlen(text);
  if(!state) idx = 0;
  while(idx < NMODELS) {
    const char *m = MODELS[idx++];
    if(!strncmp(m, text, n)) return xstrdup(m);
  }
  return 0;
}

/* Word lists and session IDs for argument completion. */
static const char *const WORDS_REFRESH[] = { "all", "tools", "mcp", "skills", "plugins", 0 };
static const char *const WORDS_PLUGINS[] = { "disable", "enable", 0 };
static const char *const WORDS_CONFIG[] = { "show", "path", "schema", "init", 0 };
static const char *const WORDS_REASONING[] = { "minimal", "low", "medium", "high", 0 };
static const char *const WORDS_API_KEY[] = { "null", "none", "off", "-", 0 };
static const char *const WORDS_ON_OFF[] = { "on", "off", "true", "false", 0 };
static const char *const *WORD_LIST = 0;

static char *word_generator(const char *text, int state) {
  static int idx;
  size_t n = strlen(text);
  if(!state) idx = 0;
  while(WORD_LIST && WORD_LIST[idx]) {
    const char *w = WORD_LIST[idx++];
    if(!strncmp(w, text, n)) return xstrdup(w);
  }
  return 0;
}

static char **SESSION_IDS = 0;
static int NSESSION_IDS = 0;

static void free_session_ids(void) {
  for(int i = 0; i < NSESSION_IDS; i++) free(SESSION_IDS[i]);
  free(SESSION_IDS);
  SESSION_IDS = 0;
  NSESSION_IDS = 0;
}

static void load_session_ids(void) {
  free_session_ids();
  DIR *d = SDIR && *SDIR ? opendir(SDIR) : 0;
  if(!d) return;
  struct dirent *e;
  int cap = 0;
  while((e = readdir(d))) {
    size_t stem = 0;
    if(!session_json_name(e->d_name, &stem)) continue;
    if(NSESSION_IDS == cap) {
      cap = cap ? cap * 2 : 16;
      SESSION_IDS = xrealloc(SESSION_IDS, (size_t)cap * sizeof *SESSION_IDS);
    }
    SESSION_IDS[NSESSION_IDS++] = xstrndup(e->d_name, stem);
  }
  closedir(d);
}

static char *session_generator(const char *text, int state) {
  static int idx;
  size_t n = strlen(text);
  if(!state) idx = 0;
  while(idx < NSESSION_IDS) {
    const char *s = SESSION_IDS[idx++];
    if(!strncmp(s, text, n)) return xstrdup(s);
  }
  return 0;
}

static const char *const *arg_words(const char *cmd) {
  if(!strcmp(cmd, "refresh")) return WORDS_REFRESH;
  if(!strcmp(cmd, "plugins")) return WORDS_PLUGINS;
  if(!strcmp(cmd, "config")) return WORDS_CONFIG;
  if(!strcmp(cmd, "reasoning") || !strcmp(cmd, "reasoning_effort")) return WORDS_REASONING;
  if(!strcmp(cmd, "api_key")) return WORDS_API_KEY;
  if(!strcmp(cmd, "verbose") || !strcmp(cmd, "stream")) return WORDS_ON_OFF;
  return 0;
}

static int builtin_command(const char *cmd) {
  for(int i = 0; CMDS[i].name; i++) if(!strcmp(CMDS[i].name, cmd)) return 1;
  return 0;
}

static char **command_completion(const char *text, int start, int end) {
  (void)end;
  rl_attempted_completion_over = 0;
  if(start == 0 && text[0] == '/') {
    rl_attempted_completion_over = 1;
    return rl_completion_matches(text, command_generator);
  }
  if(start <= 0 || rl_line_buffer[0] != '/') return 0;
  size_t ce = 1;
  while(rl_line_buffer[ce] && rl_line_buffer[ce] != ' ') ce++;
  if((size_t)start <= ce) return 0;
  char cmd[64];
  if(ce - 1 >= sizeof cmd) return 0;
  memcpy(cmd, rl_line_buffer + 1, ce - 1);
  cmd[ce - 1] = 0;
  int known = builtin_command(cmd);
  int first_arg = 1;
  for(size_t i = ce; i < (size_t)start; i++) if(rl_line_buffer[i] != ' ') first_arg = 0;
  if(!strcmp(cmd, "export")) return 0; /* keep readline filename completion */
  if(known) rl_attempted_completion_over = 1;
  if(!known || !first_arg) return 0;
  if(!strcmp(cmd, "model")) return rl_completion_matches(text, model_generator);
  if(!strcmp(cmd, "resume")) {
    load_session_ids();
    return rl_completion_matches(text, session_generator);
  }
  const char *const *words = arg_words(cmd);
  if(!words) return 0;
  WORD_LIST = words;
  return rl_completion_matches(text, word_generator);
}

static int is_cmd(const char *l, const char *name) {
  size_t n = strlen(name);
  return !strncmp(l, name, n) && (l[n] == 0 || l[n] == ' ');
}

static char *arg_of(const char *l, size_t n) {
  char *v = (char *)l + n;
  while(*v == ' ') v++;
  return v;
}

static void marker_str(char *mk, size_t n, int rc, int timed_out, int interrupted) {
  if(timed_out) snprintf(mk, n, "[exit 124: still running after %ds, so it was killed]", TO);
  else if(interrupted) snprintf(mk, n, "[exit 130: interrupted, so it was killed]");
  else snprintf(mk, n, "[exit %d]", rc);
}

static int cmd_help(char *l) {
  (void)l;
  print_help_text();
  return 0;
}

static int cmd_quit(char *l) {
  (void)l;
  QUIT = 1;
  return 0;
}

static int cmd_new(char *l) {
  char *v = arg_of(l, 4);
  reset_current_session(*v ? v : 0);
  puts("New session started.");
  return 0;
}

static int cmd_clear(char *l) {
  (void)l;
  reset_current_session(0);
  puts("Session cleared.");
  return 0;
}

static int cmd_resume(char *l) {
  char *v = arg_of(l, 7);
  if(!*v) list_sessions();
  else if(resume_session(v)) { puts("Session resumed."); print_resume_summary(stdout); }
  else printf("no session: %s\n", v);
  return 0;
}

static int cmd_fork(char *l) {
  char *v = arg_of(l, 5);
  fork_session(*v ? v : 0);
  const char *s = GS(SSN, "session_id");
  printf("Forked session: %s\n", s ? s : "");
  return 0;
}

static int cmd_export(char *l) {
  char *v = arg_of(l, 7);
  const char *path = *v ? v : "soloua-session.html";
  if(export_session(path) == 0) printf("exported to %s\n", path);
  else printf("export failed: %s\n", path);
  return 0;
}

static int cmd_usage(char *l) {
  (void)l;
  usage_info();
  return 0;
}

static int cmd_skills(char *l) {
  (void)l;
  list_skills();
  return 0;
}

static int cmd_mcp(char *l) {
  (void)l;
  mcp_list_info();
  return 0;
}

static int cmd_plugins(char *l) {
  char *v = arg_of(l, 8);
  if(!*v) {
    plugin_list_info();
    return 0;
  }
  int enabled;
  size_t n;
  if(is_cmd(v, "disable")) { enabled = 0; n = 7; }
  else if(is_cmd(v, "enable")) { enabled = 1; n = 6; }
  else {
    puts("usage: /plugins [disable|enable <name>]");
    return 0;
  }
  char *name = arg_of(v, n);
  if(!*name) {
    puts("usage: /plugins [disable|enable <name>]");
    return 0;
  }
  char *err = 0;
  if(plugin_set_enabled(name, enabled, &err) != 0) {
    printf("%s\n", err ? err : "plugin update failed");
    free(err);
    return 1;
  }
  printf("%s plugin \"%s\"\n", enabled ? "enabled" : "disabled", name);
  return 0;
}

static int cmd_refresh(char *l) {
  char *v = arg_of(l, 8);
  int all = !*v || !strcmp(v, "all");
  int tools = all || !strcmp(v, "tools");
  int mcp = all || !strcmp(v, "mcp");
  int skills = all || !strcmp(v, "skills");
  int plugins = all || !strcmp(v, "plugins");
  if(!tools && !mcp && !skills && !plugins) {
    puts("usage: /refresh [all|tools|mcp|skills|plugins]");
    return 0;
  }
  if(mcp) {
    mcp_shutdown();
    mcp_init();
    tools = 1; /* MCP tool names affect custom tool conflict checks. */
  }
  if(tools) {
    tool_custom_load_layers();
    session_tools_changed();
  }
  if(skills) {
    free_skills();
    load_skills();
    refresh_system_message();
    if(!tools) session_save();
  }
  if(tools) {
    int n = tool_custom_count();
    printf("refreshed tools: %d custom tool%s\n", n, n == 1 ? "" : "s");
  }
  if(mcp) {
    int n = mcp_tool_count();
    printf("refreshed mcp: %d tool%s\n", n, n == 1 ? "" : "s");
  }
  if(skills)
    printf("refreshed skills: %d skill%s\n", NSKILL, NSKILL == 1 ? "" : "s");
  if(plugins) {
    int n = plugin_reload();
    printf("refreshed plugins: %d plugin%s\n", n, n == 1 ? "" : "s");
  }
  return 0;
}

static int cmd_compact(char *l) {
  (void)l;
  if(!tuck_compact(1)) puts("Nothing to compact.");
  return 0;
}

static int cmd_context(char *l) {
  (void)l;
  tuck_context_info();
  return 0;
}

static int cmd_config(char *l) {
  char *v = arg_of(l, 7);
  if(!*v || !strcmp(v, "show")) config_show_info();
  else if(!strcmp(v, "path")) config_path_info();
  else if(!strcmp(v, "schema")) config_schema_info();
  else if(!strcmp(v, "init")) config_init_info();
  else config_usage(stdout);
  return 0;
}

static int cmd_models(char *l) {
  (void)l;
  json_object *r = provider_get("/models");
  if(provider_check(r, "GET", "/models")) {
    json_object *d = 0, *arr;
    const char *s = GS(r, "content");
    if(s) d = json_tokener_parse(s);
    arr = d ? G(d, "data") : 0;
    if(arr && json_object_get_type(arr) == json_type_array) {
      size_t n = json_object_array_length(arr);
      if(!n) puts("(no models)");
      for(size_t i = 0; i < n; i++) {
        s = GS(json_object_array_get_idx(arr, (int)i), "id");
        if(s) puts(s);
      }
    } else provider_error_msg("GET", "/models", "invalid response", s);
    if(d) json_object_put(d);
  }
  if(r) json_object_put(r);
  return 0;
}

static int cmd_name(char *l) {
  char *v = arg_of(l, 5);
  if(*v) {
    A(SSN, "name", S(v));
    session_save();
    printf("name = %s\n", v);
  } else {
    const char *s = GS(SSN, "name");
    puts(s && *s ? s : "unset");
  }
  return 0;
}

static int cmd_model(char *l) {
  char *v = arg_of(l, 6);
  if(*v) {
    setstr(&MOD, v);
    CFG_SRC[CK_MODEL] = CFG_SRC_RUNTIME;
    A(SSN, "model", S(MOD));
    tuck_reset_cache();
    session_save();
    printf("model = %s\n", MOD);
  } else puts(MOD && *MOD ? MOD : "unset");
  return 0;
}

static int cmd_reasoning(char *l) {
  char *v = arg_of(l, is_cmd(l, "/reasoning") ? 10 : 17);
  if(*v) {
    setstr(&RSN, v);
    CFG_SRC[CK_REASONING] = CFG_SRC_RUNTIME;
    A(SSN, "reasoning_effort", S(RSN));
    session_save();
    printf("reasoning_effort = %s\n", RSN);
  } else puts(RSN && *RSN ? RSN : "unset");
  return 0;
}

static int cmd_verbose(char *l) {
  char *v = arg_of(l, 8);
  if(*v) {
    int b = 1;
    if(!parse_bool_value(v, &b)) {
      fprintf(stderr, "soloua: /verbose: invalid value \"%s\" (use on or off)\n", v);
      return 0;
    }
    VERBOSE = b;
    CFG_SRC[CK_VERBOSE] = CFG_SRC_RUNTIME;
  }
  printf("verbose = %s\n", VERBOSE ? "true" : "false");
  return 0;
}

static int cmd_stream(char *l) {
  char *v = arg_of(l, 7);
  if(*v) {
    int b = 1;
    if(!parse_bool_value(v, &b)) {
      fprintf(stderr, "soloua: /stream: invalid value \"%s\" (use on or off)\n", v);
      return 0;
    }
    STREAM = b;
    CFG_SRC[CK_STREAM] = CFG_SRC_RUNTIME;
    A(SSN, "stream", B(STREAM));
    session_save();
  }
  printf("stream = %s\n", STREAM ? "true" : "false");
  return 0;
}

static int cmd_temperature(char *l) {
  char *v = arg_of(l, 12);
  if(*v) {
    double d = 0;
    if(!parse_double_value(v, &d)) {
      fprintf(stderr, "soloua: /temperature: invalid temperature \"%s\"\n", v);
      return 0;
    }
    TEMP = d;
    CFG_SRC[CK_TEMPERATURE] = CFG_SRC_RUNTIME;
    A(SSN, "temperature", D(TEMP));
    session_save();
    printf("temperature = %g\n", TEMP);
  } else printf("%g\n", TEMP);
  return 0;
}

static int cmd_api_key(char *l) {
  char *v = arg_of(l, 8);
  if(*v && (!strcmp(v, "null") || !strcmp(v, "none") || !strcmp(v, "off") || !strcmp(v, "-"))) {
    free(KEY); KEY = 0;
    CFG_SRC[CK_API_KEY] = CFG_SRC_RUNTIME;
  } else if(*v) {
    setstr(&KEY, v);
    CFG_SRC[CK_API_KEY] = CFG_SRC_RUNTIME;
  }
  if(*v) tuck_reset_cache();
  if(KEY) printf("api_key = set, %d chars\n", (int)strlen(KEY));
  else puts("api_key = unset");
  return 0;
}

static int cmd_endpoint(char *l) {
  char *v = arg_of(l, 9);
  if(*v) {
    setstr(&EP, v);
    strip_trailing_slashes(EP);
    CFG_SRC[CK_ENDPOINT] = CFG_SRC_RUNTIME;
    tuck_reset_cache();
    refresh_models();
  }
  printf("endpoint = %s\n", EP);
  return 0;
}

static int cmd_bang(char *l) {
  char *v = l + 1;
  while(*v == ' ') v++;
  printf("%s--- $ %s%s\n", CLR ? YEL : "", v, CLR ? OF : "");
  char *out = 0;
  int rc = 0, timed_out = 0, interrupted = 0;
  double wall = 0;
  tool_run_shell(v, TO > 0 ? (double)TO : 0, &out, &rc, &timed_out, &wall, &interrupted);
  if(out && *out) printf("%s\n", out);
  char mk[96];
  marker_str(mk, sizeof mk, rc, timed_out, interrupted);
  printf("%s%s%s\n", CLR ? GRY : "", mk, CLR ? OF : "");
  free(out);
  return rc;
}

static const CMD *find_command(const char *l) {
  if(!l || *l != '/') return 0;
  const char *name = l + 1;
  const char *sp = strchr(name, ' ');
  size_t n = sp ? (size_t)(sp - name) : strlen(name);
  for(int i = 0; CMDS[i].name; i++)
    if(strlen(CMDS[i].name) == n && !strncmp(CMDS[i].name, name, n)) return &CMDS[i];
  return 0;
}

static int run_dynamic_command(char *l) {
  const char *cn = l + 1;
  const char *sp = strchr(cn, ' ');
  size_t n = sp ? (size_t)(sp - cn) : strlen(cn);
  UCMD *uc = find_user_command_n(cn, n);
  if(uc) {
    char *v = arg_of(l, 1 + n);
    BUF b; bg(&b);
    const char *p = uc->body, *q;
    int used = 0;
    while((q = strstr(p, "$ARGUMENTS"))) {
      ba(&b, p, (size_t)(q - p));
      bs(&b, v);
      p = q + 10;
      used = 1;
    }
    bs(&b, p);
    if(!used && *v) {
      if(b.n) ba(&b, "\n\n", 2);
      bs(&b, v);
    }
    int r = ask(b.p ? b.p : "");
    bfree(&b);
    return r;
  }
  SKILL *sk = find_skill_n(cn, n);
  if(sk) {
    char *v = arg_of(l, 1 + n);
    BUF b; bg(&b);
    bf(&b, "Use the skill \"%s\". Read %s with the read tool and follow its instructions.", sk->name, sk->path);
    if(*v) bf(&b, "\n\nTask input:\n%s", v);
    int r = ask(b.p ? b.p : "");
    bfree(&b);
    return r;
  }
  printf("unknown command: %s\n", l);
  return 0;
}

static int command(char *l) {
  if(*l == '!') return cmd_bang(l);
  if(*l == '/') {
    const CMD *c = find_command(l);
    if(c) return c->fn(l);
    return run_dynamic_command(l);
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

typedef struct {
  int one;
  int resume_flag;
  const char *prompt;
  const char *config_path;
  const char *config_cmd;
} CLI;

static int is_config_cmd(const char *s) {
  return !strcmp(s, "path") || !strcmp(s, "schema") ||
         !strcmp(s, "show") || !strcmp(s, "init");
}

/* Parses arguments and handles immediate -h/-V/config info exits.
   Returns -1 to continue startup, otherwise the process exit code. */
static int parse_cli(int argc, char **argv, CLI *cli) {
  const char *prompt = 0, *config_path = 0, *config_cmd = 0;
  int resume_flag = 0, opt;
  static const struct option lopts[] = {
    {"prompt", required_argument, 0, 'p'},
    {"resume", no_argument, 0, 'r'},
    {"config", required_argument, 0, 'c'},
    {"config-info", required_argument, 0, 'C'},
    {"help", no_argument, 0, 'h'},
    {"version", no_argument, 0, 'V'},
    {0, 0, 0, 0}
  };
  while((opt = getopt_long(argc, argv, "p:rc:C:hV", lopts, 0)) != -1) {
    switch(opt) {
      case 'p': prompt = optarg; break;
      case 'r': resume_flag = 1; break;
      case 'c': config_path = optarg; break;
      case 'C': config_cmd = optarg; break;
      case 'h': print_usage(); return 0;
      case 'V': printf("soloua %s\n", SOLOUA_VERSION); return 0;
      default:
        fputs("Try 'soloua --help' for usage.\n", stderr);
        return 2;
    }
  }
  if(config_path && !*config_path) {
    fputs("soloua: -c/--config requires a non-empty path\n", stderr);
    return 2;
  }
  if(optind < argc) {
    fprintf(stderr, "soloua: unexpected argument: %s\n", argv[optind]);
    fputs("Use -p/--prompt to pass a task, or --help for usage.\n", stderr);
    return 2;
  }
  if(config_cmd) {
    if(prompt || resume_flag) {
      fputs("soloua: --config-info cannot be combined with --prompt or --resume\n", stderr);
      return 2;
    }
    if(!*config_cmd || !is_config_cmd(config_cmd)) {
      config_usage(stderr);
      return 2;
    }
    if(!strcmp(config_cmd, "schema")) { config_schema_info(); return 0; }
    if(!strcmp(config_cmd, "init")) { config_init_info(); return 0; }
  }
  if(prompt) {
    const char *q = prompt;
    while(*q && isspace((unsigned char)*q)) q++;
    if(!*q) {
      fputs("soloua: -p/--prompt requires a non-empty task\n", stderr);
      return 2;
    }
  }
  cli->one = prompt != 0;
  cli->resume_flag = resume_flag;
  cli->prompt = prompt;
  cli->config_path = config_path;
  cli->config_cmd = config_cmd;
  return -1;
}

static void init_runtime_config(void) {
  load_defaults();
  load_config_file();
  load_env_overrides();
  strip_trailing_slashes(EP);
  if(!TMP) {
    const char *e = getenv("TMPDIR");
    e = e ? e : "/tmp";
    BUF tb; bg(&tb);
    bf(&tb, "%s/soloua", e);
    TMP = tb.p;
  }
  if(!SH[0]) {
    const char *e = getenv("SHELL");
    if(!access("/bin/bash", X_OK)) snprintf(SH, sizeof SH, "/bin/bash");
    else if(e && *e && !access(e, X_OK) && strlen(e) < sizeof SH) snprintf(SH, sizeof SH, "%s", e);
    else snprintf(SH, sizeof SH, "/bin/sh");
  }
}

static void init_session_paths(void) {
  char cwd[4096];
  if(getcwd(cwd, sizeof cwd)) {
    size_t n = strlen(cwd) + 32;
    SF = malloc(n);
    if(!SF) { fputs("soloua: out of memory\n", stderr); exit(1); }
    snprintf(SF, n, "%s/.soloua_sess.json", cwd);
    SDIR = path_join(cwd, ".soloua_sessions");
  }
}

/* Loads or creates the session, then re-applies explicit startup overrides. */
static int start_session(int resume_flag) {
  char *ov_model = CFG_SET_MODEL ? xstrdup(MOD) : 0;
  char *ov_reason = CFG_SET_REASON ? xstrdup(RSN) : 0;
  int ov_temp = CFG_SET_TEMP;
  double ov_temp_val = TEMP;
  unsigned char ov_model_src = CFG_SRC[CK_MODEL], ov_reason_src = CFG_SRC[CK_REASONING], ov_temp_src = CFG_SRC[CK_TEMPERATURE];
  if(resume_flag) {
    session_load();
    if(!SSN) {
      fprintf(stderr, "soloua: failed to resume session: %s\n", SF ? SF : ".soloua_sess.json");
      free(ov_model);
      free(ov_reason);
      return 1;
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
  if(ov_model) { setstr(&MOD, ov_model); A(SSN, "model", S(ov_model)); CFG_SRC[CK_MODEL] = ov_model_src; free(ov_model); }
  if(ov_temp) { TEMP = ov_temp_val; A(SSN, "temperature", D(TEMP)); CFG_SRC[CK_TEMPERATURE] = ov_temp_src; }
  if(ov_reason) { setstr(&RSN, ov_reason); A(SSN, "reasoning_effort", S(ov_reason)); CFG_SRC[CK_REASONING] = ov_reason_src; free(ov_reason); }
  sync_session_defaults();
  return 0;
}

static void repl_loop(void) {
  char pb[64], *ln, *ac, *nx;
  refresh_models();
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
      size_t nl = strlen(nx);
      ac = xrealloc(ac, l + nl + 1);
      ac[l - 1] = '\n';
      memcpy(ac + l, nx, nl + 1);
      free(nx);
    }
    if(!ac || IN || !*ac) continue;
    if(*ac != ' ') add_history(ac);
    (void)dispatch(ac);
    free(ac);
  }
}

static void shutdown_runtime(void) {
  plugin_shutdown();
  free_user_commands();
  free_skills();
  free_models();
  free_session_ids();
  status_free();
  free(EP); free(KEY); free(MOD); free(RSN); free(SF); free(SDIR); free(TMP); free(UA); free(SESS_HDR); free(SYS);
  if(SSN) json_object_put(SSN);
}

int main(int argc, char **argv) {
  if(argc >= 2 && !strcmp(argv[1], "--plugin-worker"))
    return plugin_worker_main(argc, argv);
  setvbuf(stdout, 0, _IOLBF, 0);
  CLI cli;
  memset(&cli, 0, sizeof cli);
  int rc = parse_cli(argc, argv, &cli);
  if(rc != -1) return rc;
  CFG_FILE_ARG = cli.config_path;
  init_runtime_config();
  if(cli.config_cmd && !strcmp(cli.config_cmd, "path")) { config_path_info(); return 0; }
  init_session_paths();
  if(cli.config_cmd) {
    config_show_info();
    return 0;
  }
  if(cli.resume_flag && (!SF || !path_exists(SF))) {
    fprintf(stderr, "soloua: no current session to resume: %s\n", SF ? SF : ".soloua_sess.json");
    return 1;
  }
  struct stat st;
  if(stat(TMP, &st)) mkdir_p(TMP);
  signal(SIGINT, onint);
  signal(SIGPIPE, SIG_IGN);
  load_user_commands();
  load_skills();
  mcp_init();
  plugin_init();
  rl_signal_event_hook = ci_hook;
  rl_attempted_completion_function = command_completion;
  if(start_session(cli.resume_flag) != 0) return 1;
  char *task = xstrdup(cli.prompt ? cli.prompt : "");
  TTY = isatty(1);
  if(!TTY || CFG_NO_COLOR) CLR = 0;
  FILE *BN = cli.one ? stderr : stdout;
  fprintf(BN, "%sAgent Soloua ready%s%s [%s | %s | %s]%s\n", CLR ? BLD : "", CLR ? OF : "", CLR ? GRY : "", EP, MOD, RSN, CLR ? OF : "");
  if(cli.resume_flag) {
    fprintf(BN, "Session resumed.\n");
    print_resume_summary(BN);
  }
  if(!cli.one) {
    char *gcmd = greeting_commands();
    fprintf(BN, "%s%s%s\n", CLR ? GRY : "", gcmd, CLR ? OF : "");
    free(gcmd);
    fprintf(BN, "%s  !cmd   run a shell command directly%s\n", CLR ? GRY : "", CLR ? OF : "");
    fprintf(BN, "%sAnything else is sent to the agent as a task.%s\n", CLR ? GRY : "", CLR ? OF : "");
    fflush(BN);
  }
  if(cli.one) { IN = 0; rc = dispatch(task); free(task); status_free(); return rc; }
  free(task);
  repl_loop();
  shutdown_runtime();
  return 0;
}
