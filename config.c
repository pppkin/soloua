/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: configuration loading, validation and config query text.
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Configuration (line-oriented key = value; environment overrides file)     */

enum {
  CFG_SECRET = 1u,
  CFG_ENV_EMPTY = 2u,
  CFG_ENV_PRESENCE = 4u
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
      if(*val) { setstr(&SOLOUA_CUR->tmp, val); changed = 1; }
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
      SOLOUA_CUR->to = (int)v;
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
      if(!strcasecmp(val, "auto")) { SOLOUA_CUR->cfg_context_window = 0; changed = 1; }
      else {
        long v = 0;
        if(parse_size_value(val, &v) != 0 || v <= 0) {
          fprintf(stderr, "soloua: %s: invalid context_window \"%s\"\n", where, val);
          break;
        }
        SOLOUA_CUR->cfg_context_window = v;
        changed = 1;
      }
      break;
    case CK_RESERVE_TOKENS: {
      long v = 0;
      if(parse_size_value(val, &v) != 0) {
        fprintf(stderr, "soloua: %s: invalid reserve_tokens \"%s\"\n", where, val);
        break;
      }
      SOLOUA_CUR->cfg_reserve_tokens = v;
      changed = 1;
      break;
    }
    case CK_CUT_AT: {
      double d = 0;
      if(!parse_double_value(val, &d) || !(d > 0.0 && d <= 1.0)) {
        fprintf(stderr, "soloua: %s: invalid cut_at \"%s\" (must be > 0 and <= 1)\n", where, val);
        break;
      }
      SOLOUA_CUR->cfg_cut_at = d;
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

void load_defaults(void) {
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++) {
    const CFG_DEF *d = &CFGS[i];
    apply_setting(CFG_SRC_DEFAULT, "default", d->key, d->def ? d->def : "");
  }
}

void load_config_file(void) {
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

void load_env_overrides(void) {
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

static void config_lookup_docs(BUF *b, const char *prefix) {
  static const char *const lines[] = {
    "Config file lookup (first match wins):",
    "  1. -c/--config (the file itself), when given",
    "  2. $SOLOUA_CONFIG (the file itself), when set and non-empty",
    "  3. $XDG_CONFIG_HOME/soloua/config, when XDG_CONFIG_HOME is set and non-empty",
    "  4. $HOME/.config/soloua/config, when HOME is set and non-empty",
    "  5. otherwise no config file is read",
    0
  };
  for(int i = 0; lines[i]; i++) bf(b, "%s%s\n", prefix ? prefix : "", lines[i]);
}

char *config_schema_text(void) {
  BUF b; bg(&b);
  bs(&b, "Soloua configuration schema\n");
  bs(&b, "Format: one key = value per line; '#' starts a comment. Surrounding whitespace is trimmed;\n");
  bs(&b, "there is no quoting or multiline syntax. Empty values keep the default except session_header,\n");
  bs(&b, "where empty disables the header. Unknown keys and invalid values are rejected.\n");
  bs(&b, "Precedence: defaults < config file < environment < resumed session file (model, reasoning_effort, temperature) < runtime commands.\n");
  bs(&b, "\n");
  config_lookup_docs(&b, 0);
  bs(&b, "\n");
  bf(&b, "%-18s %-13s %-22s %-22s %s\n", "key", "type", "default", "environment", "description");
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++) {
    const CFG_DEF *d = &CFGS[i];
    bf(&b, "  %-16s %-13s %-22s %-22s %s\n", d->key, d->type, cfg_default_label(d),
       d->env ? d->env : "-", d->desc);
    if(d->flags & CFG_SECRET) bf(&b, "  %-16s never printed by config show; keep it out of version control\n", "");
  }
  return b.p;
}

char *config_init_text(void) {
  BUF b; bg(&b);
  bs(&b, "# Soloua configuration template (generated by `soloua -C init`)\n");
  bs(&b, "#\n");
  bs(&b, "# Format: one key = value per line; '#' starts a comment; no quoting or multiline values.\n");
  bs(&b, "# Precedence: defaults < config file < environment < resumed session file < runtime commands.\n");
  bs(&b, "#\n");
  config_lookup_docs(&b, "# ");
  bs(&b, "# Empty values keep the default except session_header (empty disables it).\n");
  for(size_t i = 0; i < sizeof(CFGS) / sizeof(CFGS[0]); i++) {
    const CFG_DEF *d = &CFGS[i];
    bs(&b, "\n");
    bf(&b, "# %s\n", d->desc);
    if(d->env) bf(&b, "# Environment variable: %s\n", d->env);
    if(d->flags & CFG_SECRET) bs(&b, "# Keep this file private; do not commit a real key.\n");
    bf(&b, "%s =%s%s\n", d->key, (d->def && *d->def) ? " " : "", d->def ? d->def : "");
  }
  return b.p;
}

char *config_path_text(void) {
  BUF b; bg(&b);
  char *sel = config_file_path();
  bs(&b, "Config file lookup (first match wins):\n");
  int n = 1, selected = 0;
  const char *cfg = getenv("SOLOUA_CONFIG");
  int has_cfg = cfg && *cfg;
  char *xp = config_xdg_file();
  char *hp = config_home_file();
  if(CFG_FILE_ARG && *CFG_FILE_ARG) {
    bf(&b, "  %d. -c/--config = %s (selected)\n", n++, CFG_FILE_ARG);
    selected = 1;
  }
  bf(&b, "  %d. $SOLOUA_CONFIG = %s%s\n", n++, has_cfg ? cfg : "(unset)",
     has_cfg ? (selected ? "" : " (selected)") : "");
  if(has_cfg && !selected) selected = 1;
  bf(&b, "  %d. $XDG_CONFIG_HOME/soloua/config = %s%s\n", n++, xp ? xp : "(skip)",
     xp && !selected ? " (selected)" : "");
  if(xp && !selected) selected = 1;
  bf(&b, "  %d. $HOME/.config/soloua/config = %s%s\n", n++, hp ? hp : "(skip)",
     hp && !selected ? " (selected)" : "");
  bf(&b, "  %d. otherwise no config file\n", n);
  free(xp);
  free(hp);
  if(!sel) bs(&b, "selected config file: (none)\n");
  else {
    bf(&b, "selected config file: %s\n", sel);
    if(CFG_FILE && !strcmp(CFG_FILE, sel) && CFG_FILE_LOADED) bs(&b, "state: loaded\n");
    else if(path_exists(sel)) bs(&b, "state: present (not loaded)\n");
    else bs(&b, "state: not found\n");
  }
  char *d = config_dir();
  bf(&b, "config dir: %s\n", d ? d : "(none)");
  free(d);
  free(sel);
  return b.p;
}

char *config_show_text(void) {
  BUF b; bg(&b);
  bs(&b, "Effective configuration (source in parentheses):\n");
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
      case CK_TIMEOUT: snprintf(buf, sizeof buf, "%d", SOLOUA_CUR->to); break;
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
    bf(&b, "  %-16s = %s (%s)\n", d->key, val, cfg_source_name(CFG_SRC[d->id]));
  }
  return b.p;
}
