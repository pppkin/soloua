/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine: tool call dispatch and the agent turn loop.
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "engine.h"
#include <ctype.h>

/* ------------------------------------------------------------------------- */
/* Tool calls in the agent loop                                              */

static int execute_tool_calls(json_object *tc, int *ran_out) {
  soloua_ctx *ctx = SOLOUA_CUR;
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
      json_object *ev = ev_new("tool_start");
      A(ev, "name", S(name));
      A(ev, "args", json_object_get(args));
      if(id && *id) A(ev, "id", S(id));
      eng_emit(ev);
      ctx->tool_id = id;
      tool_execute(name, args, &res, 0, 0);
      ctx->tool_id = 0;
      if(res.dispatched) ran++;
      out_text = xstrdup(res.text ? res.text : "");
      json_object *ev2 = ev_new("tool_end");
      A(ev2, "name", S(name));
      A(ev2, "is_error", B(res.is_error ? 1 : 0));
      A(ev2, "output", S(out_text));
      if(id && *id) A(ev2, "id", S(id));
      eng_emit(ev2);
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
    if(ctx->in) {
      ctx->in = 0;
      emit_text("notice", "interrupted");
      *ran_out = ran;
      return 130;
    }
  }
  *ran_out = ran;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Agent loop                                                                */

static void usage_totals(long long *pt, long long *ct, long long *tt) {
  json_object *us = SSN ? G(SSN, "usage") : 0;
  *pt = us ? jll(us, "prompt_tokens") : 0;
  *ct = us ? jll(us, "completion_tokens") : 0;
  *tt = us ? jll(us, "total_tokens") : 0;
}

int ask(const char *in, json_object *images) {
  soloua_ctx *ctx = SOLOUA_CUR;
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
  if(images && json_object_get_type(images) == json_type_array &&
     json_object_array_length(images) > 0)
    A(um, "images", json_object_get(images));
  free(hooked);
  json_object_array_add(ms, um);
  session_save();
  for(;;) {
    ctx->in = 0;
    emit_type("request");
    tuck_maybe_compact();
    int live = 0;
    char *body = request_body();
    json_object *d = hq_chat(body, &live);
    free(body);
    {
      json_object *o = ev_new("response_ready");
      A(o, "live", B(live));
      eng_emit(o);
    }
    const char *raw = d ? GS(d, "content") : 0;
    json_object *p = d ? G(d, "parsed") : 0;
    if(p) json_object_get(p);
    else if(raw) p = json_tokener_parse(raw);
    json_object *m = 0;
    json_object *ch = p ? G(p, "choices") : 0;
    if(ch && json_object_get_type(ch) == json_type_array && json_object_array_length(ch))
      m = G(json_object_array_get_idx(ch, 0), "message");
    if(ctx->in) {
      emit_text("notice", "interrupted");
      rc = 130;
    } else if(!d || !GB(d, "success", 0)) {
      provider_check(d, "POST", "/chat/completions");
      rc = 1;
    } else if(!p || json_object_get_type(p) != json_type_object || !m || json_object_get_type(m) != json_type_object) {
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
      if(rs && *rs) {
        emit_text("reasoning", rs);
        emit_type("reasoning_end");
      }
      if(co && *co) {
        setstr(&last_reply, co);
        emit_text("text", co);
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
      long long up0 = 0, uc0 = 0, ut0 = 0, up1 = 0, uc1 = 0, ut1 = 0;
      usage_totals(&up0, &uc0, &ut0);
      rc = execute_tool_calls(tc, &ran);
      /* Tools that spend tokens on our behalf (subagent) record them in the
         session usage; count that delta in this turn's totals. */
      usage_totals(&up1, &uc1, &ut1);
      tpt += up1 - up0;
      tct += uc1 - uc0;
      ttt += ut1 - ut0;
      json_object_put(p);
      json_object_put(d);
      if(rc) break;
      if(ran > 0) dead_rounds = 0;
      else if(++dead_rounds >= 3) {
        emit_text("notice", "no valid tool call in three consecutive rounds, stopping the turn");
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
  {
    json_object *te = ev_new("turn_end");
    A(te, "status", S(rc == 0 ? "ok" : (rc == 130 ? "interrupted" : "error")));
    A(te, "model", S(model));
    A(te, "duration", D(now_mono() - t0));
    A(te, "requests", N(treq));
    A(te, "prompt_tokens", json_object_new_int64(tpt));
    A(te, "completion_tokens", json_object_new_int64(tct));
    A(te, "total_tokens", json_object_new_int64(ttt));
    A(te, "reply", S(last_reply ? last_reply : ""));
    eng_emit(te);
  }
  plugin_turn_end_hook(rc == 0 ? "ok" : (rc == 130 ? "interrupted" : "error"),
                       last_reply ? last_reply : "",
                       (long long)((now_mono() - t0) * 1000.0));
  free(last_reply);
  return rc;
}
