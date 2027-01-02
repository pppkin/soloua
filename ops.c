/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: soloua_op operations (models, refresh, expand, config, sessions).
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <dirent.h>

/* ------------------------------------------------------------------------- */
/* Operations                                                                */

static char *ret_json(json_object *o) {
  const char *s = json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN);
  char *r = xstrdup(s ? s : "{}");
  json_object_put(o);
  return r;
}

static char *res_err_val(const char *kind, const char *v) {
  BUF b; bg(&b);
  bf(&b, "invalid %s \"%s\"", kind, v ? v : "");
  json_object *o = json_object_new_object();
  A(o, "error", S(b.p ? b.p : ""));
  bfree(&b);
  return ret_json(o);
}

static json_object *list_skills_json(void) {
  json_object *arr = json_object_new_array();
  for(int i = 0; i < NSKILL; i++) {
    json_object *o = json_object_new_object();
    A(o, "name", S(SKILLS[i].name));
    A(o, "desc", S(SKILLS[i].desc));
    A(o, "path", S(SKILLS[i].path));
    json_object_array_add(arr, o);
  }
  return arr;
}

static json_object *list_commands_json(void) {
  json_object *arr = json_object_new_array();
  for(int i = 0; i < NUCMD; i++) {
    json_object *o = json_object_new_object();
    A(o, "name", S(UCMDS[i].name));
    A(o, "desc", S(UCMDS[i].desc));
    json_object_array_add(arr, o);
  }
  return arr;
}

static json_object *context_info_json(void) { return tuck_context_info(); }

/* Conversation messages without the system prompt or image payloads; front
   ends render transcripts from this instead of reading session files. */
static json_object *transcript_json(void) {
  json_object *arr = json_object_new_array();
  json_object *ms = SSN ? G(SSN, "messages") : 0;
  if(ms && json_object_get_type(ms) == json_type_array) {
    for(size_t i = 0; i < json_object_array_length(ms); i++) {
      json_object *m = json_object_array_get_idx(ms, (int)i);
      if(!m || json_object_get_type(m) != json_type_object) continue;
      const char *role = GS(m, "role");
      if(!role || !strcmp(role, "system")) continue;
      json_object *o = json_object_new_object();
      A(o, "role", S(role));
      const char *s = GS(m, "content");
      if(s) A(o, "content", S(s));
      s = GS(m, "reasoning");
      if(!s) s = GS(m, "reasoning_content");
      if(s) A(o, "reasoning", S(s));
      s = GS(m, "tool_call_id");
      if(s) A(o, "tool_call_id", S(s));
      json_object *tc = G(m, "tool_calls");
      if(tc && json_object_get_type(tc) == json_type_array) A(o, "tool_calls", json_object_get(tc));
      json_object *imgs = G(m, "images");
      if(imgs && json_object_get_type(imgs) == json_type_array)
        A(o, "images", N((int)json_object_array_length(imgs)));
      json_object_array_add(arr, o);
    }
  }
  json_object *out = json_object_new_object();
  A(out, "messages", arr);
  json_object *co = SSN ? G(SSN, "compaction") : 0;
  if(co && json_object_get_type(co) == json_type_object) {
    json_object *c = json_object_new_object();
    A(c, "first_kept_index", N(GN(co, "first_kept_index", 0)));
    A(c, "tokens_before", N(GN(co, "tokens_before", 0)));
    A(out, "compaction", c);
  }
  return out;
}

/* Everything a front end needs to show one session, in a single round trip. */
static json_object *status_json(void) {
  json_object *out = json_object_new_object();
  A(out, "endpoint", S(EP ? EP : ""));
  A(out, "model", S(MOD ? MOD : ""));
  A(out, "reasoning", S(RSN ? RSN : ""));
  A(out, "temperature", D(TEMP));
  A(out, "stream", B(STREAM));
  A(out, "verbose", B(VERBOSE));
  A(out, "no_color", B(CFG_NO_COLOR));
  A(out, "reasoning_color", N(REASONING_COLOR));
  A(out, "tool_color", N(TOOL_COLOR));
  A(out, "timeout", N(SOLOUA_CUR->to));
  A(out, "session_file", S(SF ? SF : ""));
  A(out, "workspace", S(SOLOUA_CUR->workspace ? SOLOUA_CUR->workspace : ""));
  char *cfgdir = config_dir();
  A(out, "config_dir", S(cfgdir ? cfgdir : ""));
  free(cfgdir);
  A(out, "session_id", S(GS(SSN, "session_id") ? GS(SSN, "session_id") : ""));
  A(out, "session_name", S(GS(SSN, "name") ? GS(SSN, "name") : ""));
  A(out, "version", S(SOLOUA_VERSION));
  A(out, "abi", N(SOLOUA_ABI_VERSION));
  return out;
}

static char *op_models(json_object *a) {
  (void)a;
  json_object *out = json_object_new_object();
  json_object *r = provider_get("/models");
  if(provider_check(r, "GET", "/models")) {
    json_object *d = 0, *arr;
    const char *s = GS(r, "content");
    if(s) d = json_tokener_parse(s);
    arr = d ? G(d, "data") : 0;
    if(arr && json_object_get_type(arr) == json_type_array) {
      json_object *list = json_object_new_array();
      size_t n = json_object_array_length(arr);
      for(size_t i = 0; i < n; i++) {
        s = GS(json_object_array_get_idx(arr, (int)i), "id");
        if(s) json_object_array_add(list, S(s));
      }
      A(out, "models", list);
    } else provider_error_msg("GET", "/models", "invalid response", s);
    if(d) json_object_put(d);
  }
  if(r) json_object_put(r);
  return ret_json(out);
}

static char *op_refresh(json_object *a) {
  const char *what = GS(a, "what");
  if(!what) what = "all";
  int all = !strcmp(what, "all");
  int tools = all || !strcmp(what, "tools");
  int mcp = all || !strcmp(what, "mcp");
  int skills = all || !strcmp(what, "skills");
  int plugins = all || !strcmp(what, "plugins");
  json_object *out = json_object_new_object();
  if(!tools && !mcp && !skills && !plugins) {
    A(out, "error", S("usage"));
    return ret_json(out);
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
  if(tools) A(out, "tools", N(tool_custom_count()));
  if(mcp) A(out, "mcp", N(mcp_tool_count()));
  if(skills) A(out, "skills", N(NSKILL));
  if(plugins) A(out, "plugins", N(plugin_reload()));
  return ret_json(out);
}

static char *op_expand(json_object *a) {
  const char *line = GS(a, "line");
  if(!line) line = "";
  json_object *out = json_object_new_object();
  const char *sp = strchr(line, ' ');
  size_t n = sp ? (size_t)(sp - line) : strlen(line);
  UCMD *uc = find_user_command_n(line, n);
  const char *v = line + n;
  while(*v == ' ') v++;
  if(uc) {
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
    A(out, "prompt", S(b.p ? b.p : ""));
    bfree(&b);
    return ret_json(out);
  }
  SKILL *sk = find_skill_n(line, n);
  if(sk) {
    BUF b; bg(&b);
    bf(&b, "Use the skill \"%s\". Read %s with the read tool and follow its instructions.", sk->name, sk->path);
    if(*v) bf(&b, "\n\nTask input:\n%s", v);
    A(out, "prompt", S(b.p ? b.p : ""));
    bfree(&b);
    return ret_json(out);
  }
  A(out, "unknown", B(1));
  return ret_json(out);
}

char *soloua_sessions(const char *workspace) {
  char *dir = workspace && *workspace ? path_join(workspace, ".soloua_sessions") : 0;
  json_object *out = json_object_new_object();
  A(out, "sessions", sessions_list_at(dir));
  free(dir);
  return ret_json(out);
}

char *soloua_op(soloua_ctx *ctx, const char *op, const char *args_json) {
  if(!ctx || !op) return 0;
  SOLOUA_CUR = ctx;
  ctx->in = 0;
  json_object *a = 0;
  if(args_json && *args_json) {
    a = json_tokener_parse(args_json);
    if(a && json_object_get_type(a) != json_type_object) { json_object_put(a); a = 0; }
  }
  json_object *out = json_object_new_object();
  char *ret = 0;
  const char *s;

  if(!strcmp(op, "status")) {
    json_object_put(out);
    ret = ret_json(status_json());
  } else if(!strcmp(op, "state")) {
    json_object_put(out);
    json_object *st = json_object_new_object();
    A(st, "status", status_json());
    A(st, "context", context_info_json());
    A(st, "transcript", transcript_json());
    ret = ret_json(st);
  } else if(!strcmp(op, "config")) {
    const char *act = GS(a, "action");
    if(!act || !*act) act = "show";
    char *text;
    if(!strcmp(act, "show")) text = config_show_text();
    else if(!strcmp(act, "path")) text = config_path_text();
    else if(!strcmp(act, "schema")) text = config_schema_text();
    else if(!strcmp(act, "init")) text = config_init_text();
    else { A(out, "error", S("usage")); ret = ret_json(out); text = 0; }
    if(text) { A(out, "text", S(text)); free(text); ret = ret_json(out); }
  } else if(!strcmp(op, "new")) {
    reset_current_session(GS(a, "name"));
    A(out, "ok", B(1));
    ret = ret_json(out);
  } else if(!strcmp(op, "clear")) {
    reset_current_session(0);
    A(out, "ok", B(1));
    ret = ret_json(out);
  } else if(!strcmp(op, "resume")) {
    s = GS(a, "id");
    if(s && *s) {
      A(out, "resumed", B(resume_session(s)));
    } else {
      A(out, "sessions", sessions_list());
    }
    ret = ret_json(out);
  } else if(!strcmp(op, "session_info")) {
    const char *lu, *la;
    session_tails(&lu, &la);
    s = GS(SSN, "session_id");
    A(out, "session_id", S(s ? s : ""));
    s = GS(SSN, "name");
    A(out, "name", S(s ? s : ""));
    A(out, "last_user", S(lu ? lu : ""));
    A(out, "last_assistant", S(la ? la : ""));
    ret = ret_json(out);
  } else if(!strcmp(op, "fork")) {
    fork_session(GS(a, "name"));
    s = GS(SSN, "session_id");
    A(out, "session_id", S(s ? s : ""));
    ret = ret_json(out);
  } else if(!strcmp(op, "export")) {
    s = GS(a, "path");
    if(!s || !*s) s = "soloua-session.html";
    A(out, "ok", B(export_session(s) == 0));
    A(out, "path", S(s));
    ret = ret_json(out);
  } else if(!strcmp(op, "usage")) {
    json_object *us = G(SSN, "usage");
    if(!us || json_object_get_type(us) != json_type_object) A(out, "none", B(1));
    else {
      A(out, "requests", json_object_new_int64(jll(us, "requests")));
      A(out, "prompt_tokens", json_object_new_int64(jll(us, "prompt_tokens")));
      A(out, "completion_tokens", json_object_new_int64(jll(us, "completion_tokens")));
      A(out, "total_tokens", json_object_new_int64(jll(us, "total_tokens")));
      A(out, "cached_tokens", json_object_new_int64(jll(us, "cached_tokens")));
    }
    ret = ret_json(out);
  } else if(!strcmp(op, "skills")) {
    A(out, "skills", list_skills_json());
    ret = ret_json(out);
  } else if(!strcmp(op, "commands")) {
    A(out, "commands", list_commands_json());
    ret = ret_json(out);
  } else if(!strcmp(op, "expand")) {
    json_object_put(out);
    ret = op_expand(a);
  } else if(!strcmp(op, "mcp")) {
    json_object_put(out);
    ret = ret_json(mcp_list_info());
  } else if(!strcmp(op, "plugins")) {
    const char *act = GS(a, "action");
    if(act && !strcmp(act, "enable")) {
      char *err = 0;
      s = GS(a, "name");
      if(plugin_set_enabled(s ? s : "", 1, &err) != 0) {
        A(out, "ok", B(0));
        A(out, "error", S(err ? err : "plugin update failed"));
        free(err);
      } else {
        A(out, "ok", B(1));
        A(out, "name", S(s ? s : ""));
        A(out, "enabled", B(1));
      }
      ret = ret_json(out);
    } else if(act && !strcmp(act, "disable")) {
      char *err = 0;
      s = GS(a, "name");
      if(plugin_set_enabled(s ? s : "", 0, &err) != 0) {
        A(out, "ok", B(0));
        A(out, "error", S(err ? err : "plugin update failed"));
        free(err);
      } else {
        A(out, "ok", B(1));
        A(out, "name", S(s ? s : ""));
        A(out, "enabled", B(0));
      }
      ret = ret_json(out);
    } else {
      json_object_put(out);
      ret = ret_json(plugin_list_info());
    }
  } else if(!strcmp(op, "refresh")) {
    json_object_put(out);
    ret = op_refresh(a);
  } else if(!strcmp(op, "compact")) {
    A(out, "compacted", B(tuck_compact(1)));
    ret = ret_json(out);
  } else if(!strcmp(op, "context")) {
    json_object_put(out);
    ret = ret_json(context_info_json());
  } else if(!strcmp(op, "transcript")) {
    json_object_put(out);
    ret = ret_json(transcript_json());
  } else if(!strcmp(op, "models")) {
    json_object_put(out);
    ret = op_models(a);
  } else if(!strcmp(op, "model")) {
    s = GS(a, "set");
    if(s && *s) {
      setstr(&MOD, s);
      CFG_SRC[CK_MODEL] = CFG_SRC_RUNTIME;
      A(SSN, "model", S(MOD));
      tuck_reset_cache();
      session_save();
    }
    A(out, "model", S(MOD ? MOD : ""));
    ret = ret_json(out);
  } else if(!strcmp(op, "reasoning")) {
    s = GS(a, "set");
    if(s && *s) {
      setstr(&RSN, s);
      CFG_SRC[CK_REASONING] = CFG_SRC_RUNTIME;
      A(SSN, "reasoning_effort", S(RSN));
      session_save();
    }
    A(out, "reasoning", S(RSN ? RSN : ""));
    ret = ret_json(out);
  } else if(!strcmp(op, "verbose")) {
    s = GS(a, "set");
    if(s && *s) {
      int b = 1;
      if(!parse_bool_value(s, &b)) {
        BUF eb; bg(&eb);
        bf(&eb, "invalid value \"%s\" (use on or off)", s);
        json_object *eo = json_object_new_object();
        A(eo, "error", S(eb.p ? eb.p : ""));
        bfree(&eb);
        json_object_put(out);
        ret = ret_json(eo);
      } else { VERBOSE = b; CFG_SRC[CK_VERBOSE] = CFG_SRC_RUNTIME; }
    }
    if(!ret) { A(out, "verbose", B(VERBOSE)); ret = ret_json(out); }
  } else if(!strcmp(op, "stream")) {
    s = GS(a, "set");
    if(s && *s) {
      int b = 1;
      if(!parse_bool_value(s, &b)) {
        BUF eb; bg(&eb);
        bf(&eb, "invalid value \"%s\" (use on or off)", s);
        json_object *eo = json_object_new_object();
        A(eo, "error", S(eb.p ? eb.p : ""));
        bfree(&eb);
        json_object_put(out);
        ret = ret_json(eo);
      } else {
        STREAM = b;
        CFG_SRC[CK_STREAM] = CFG_SRC_RUNTIME;
        A(SSN, "stream", B(STREAM));
        session_save();
      }
    }
    if(!ret) { A(out, "stream", B(STREAM)); ret = ret_json(out); }
  } else if(!strcmp(op, "temperature")) {
    s = GS(a, "set");
    if(s && *s) {
      double d = 0;
      if(!parse_double_value(s, &d)) {
        json_object_put(out);
        ret = res_err_val("temperature", s);
      }
      else {
        TEMP = d;
        CFG_SRC[CK_TEMPERATURE] = CFG_SRC_RUNTIME;
        A(SSN, "temperature", D(TEMP));
        session_save();
        A(out, "temperature", D(TEMP));
        ret = ret_json(out);
      }
    } else {
      A(out, "temperature", D(TEMP));
      ret = ret_json(out);
    }
  } else if(!strcmp(op, "name")) {
    s = GS(a, "set");
    if(s && *s) {
      A(SSN, "name", S(s));
      session_save();
    }
    s = GS(SSN, "name");
    A(out, "name", S(s ? s : ""));
    ret = ret_json(out);
  } else if(!strcmp(op, "api_key")) {
    s = GS(a, "set");
    if(GB(a, "clear", 0)) {
      free(KEY); KEY = 0;
      CFG_SRC[CK_API_KEY] = CFG_SRC_RUNTIME;
      tuck_reset_cache();
    } else if(s && *s) {
      setstr(&KEY, s);
      CFG_SRC[CK_API_KEY] = CFG_SRC_RUNTIME;
      tuck_reset_cache();
    }
    A(out, "set", B(KEY && *KEY));
    A(out, "length", N(KEY ? (int)strlen(KEY) : 0));
    ret = ret_json(out);
  } else if(!strcmp(op, "endpoint")) {
    s = GS(a, "set");
    if(s && *s) {
      setstr(&EP, s);
      strip_trailing_slashes(EP);
      CFG_SRC[CK_ENDPOINT] = CFG_SRC_RUNTIME;
      tuck_reset_cache();
      refresh_models();
    }
    A(out, "endpoint", S(EP ? EP : ""));
    ret = ret_json(out);
  } else if(!strcmp(op, "shell")) {
    char *outp = 0;
    int rc = 0;
    SHELL_OUTCOME outcome = SHELL_OK;
    double wall = 0;
    s = GS(a, "command");
    tool_run_shell(s ? s : "", TO > 0 ? (double)TO : 0, &outp, &rc, &outcome, &wall);
    A(out, "output", S(outp ? outp : ""));
    A(out, "exit_code", N(rc));
    A(out, "timed_out", B(outcome == SHELL_TIMED_OUT));
    A(out, "interrupted", B(outcome == SHELL_INTERRUPTED));
    A(out, "output_limited", B(outcome == SHELL_TOO_LARGE));
    A(out, "timeout", N(TO));
    free(outp);
    ret = ret_json(out);
  } else if(!strcmp(op, "model_ids")) {
    if(GB(a, "refresh", 0)) refresh_models();
    json_object *arr = json_object_new_array();
    for(int i = 0; i < NMODELS; i++) json_object_array_add(arr, S(MODELS[i]));
    A(out, "models", arr);
    ret = ret_json(out);
  } else if(!strcmp(op, "session_ids")) {
    json_object *arr = json_object_new_array();
    DIR *d = SDIR && *SDIR ? opendir(SDIR) : 0;
    if(d) {
      struct dirent *e;
      while((e = readdir(d))) {
        size_t stem = 0;
        if(!session_json_name(e->d_name, &stem)) continue;
        char *id = xstrndup(e->d_name, stem);
        json_object_array_add(arr, S(id));
        free(id);
      }
      closedir(d);
    }
    A(out, "ids", arr);
    ret = ret_json(out);
  } else {
    A(out, "error", S("unknown op"));
    ret = ret_json(out);
  }
  if(a) json_object_put(a);
  return ret;
}
