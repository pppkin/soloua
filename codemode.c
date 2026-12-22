#include "soloua.h"
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <luajit.h>
#include <math.h>
#include <ctype.h>
#include <errno.h>

#define CM_MEMORY_LIMIT (256u * 1024u * 1024u)
#define CM_MAX_OUTPUT_CHARS (16u * 1024u * 1024u)
#define CM_MAX_OUTPUT_ITEMS 100000
#define CM_MAX_STORE_VALUE 262144
#define CM_MAX_STORE_TOTAL 1048576
#define DEFAULT_MAX_OUTPUT_TOKENS 10000
#define JSON_PLAIN (JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE)

typedef struct {
  size_t used, limit;
  int failed;
  void *cm;
} LUA_MEM;

typedef struct {
  char *data;
  size_t len;
} OUT_ITEM;

typedef struct {
  char *name;
  int ok;
} CALL_REC;

enum { CM_ERR_NONE = 0, CM_ERR_LUA, CM_ERR_TIMEOUT, CM_ERR_INTERRUPT, CM_ERR_OUTPUT };

typedef struct {
  LUA_MEM mem;
  double deadline;
  int timeout_ms;
  int exited;
  int error_kind;
  OUT_ITEM *items;
  size_t nitems, cap_items;
  BUF console;
  int console_calls;
  size_t out_chars;
  size_t out_calls;
  json_object *store;
  int store_dirty;
  CALL_REC *calls;
  size_t ncalls, cap_calls;
  char out_err[160];
} CM;

static void *cm_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
  LUA_MEM *m = ud;
  if(!ptr) osize = 0;
  if(nsize == 0) {
    if(ptr) {
      free(ptr);
      m->used -= osize;
    }
    return NULL;
  }
  size_t newused = m->used - osize + nsize;
  if(newused > m->limit) { m->failed = 1; return NULL; }
  void *np = realloc(ptr, nsize);
  if(!np) { m->failed = 1; return NULL; }
  m->used = newused;
  return np;
}

static CM *cm_from_L(lua_State *L) {
  void *ud = 0;
  lua_getallocf(L, &ud);
  return ud ? ((LUA_MEM *)ud)->cm : 0;
}
static CM *cm_up(lua_State *L) { return (CM *)lua_touserdata(L, lua_upvalueindex(1)); }

static void cm_check(lua_State *L, CM *cm) {
  if(!cm) return;
  if(cm->exited) luaL_error(L, "__soloua_exit__");
  if(IN) {
    cm->error_kind = CM_ERR_INTERRUPT;
    luaL_error(L, "Script interrupted");
  }
  if(cm->deadline > 0 && now_mono() >= cm->deadline) {
    cm->error_kind = CM_ERR_TIMEOUT;
    luaL_error(L, "Execution timed out after %d ms", cm->timeout_ms);
  }
}
static void cm_hook(lua_State *L, lua_Debug *ar) {
  (void)ar;
  CM *cm = cm_from_L(L);
  cm_check(L, cm);
}

/* ------------------------------------------------------------------------- */
/* Lua <-> JSON                                                              */

typedef struct {
  lua_State *L;
  const void *stack[64];
  int depth;
  char err[256];
} L2J;

static void l2j_err(L2J *st, const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  vsnprintf(st->err, sizeof st->err, fmt, ap);
  va_end(ap);
}
static int absidx(lua_State *L, int i) {
  return i > 0 ? i : lua_gettop(L) + i + 1;
}

typedef struct { char *key; json_object *val; } KV;
static int kv_cmp(const void *a, const void *b) {
  return strcmp(((const KV *)a)->key, ((const KV *)b)->key);
}

static json_object *lua2json(L2J *st, int idx) {
  lua_State *L = st->L;
  int base = lua_gettop(L);
  idx = absidx(L, idx);
  int type = lua_type(L, idx);
  switch(type) {
    case LUA_TNIL: return json_object_new_null();
    case LUA_TBOOLEAN: return json_object_new_boolean(lua_toboolean(L, idx));
    case LUA_TNUMBER: {
      double d = (double)lua_tonumber(L, idx);
      if(isnan(d) || isinf(d)) { l2j_err(st, "cannot serialize non-finite number"); return NULL; }
      if(d >= -9007199254740992.0 && d <= 9007199254740992.0 && floor(d) == d)
        return json_object_new_int64((int64_t)d);
      return json_object_new_double(d);
    }
    case LUA_TSTRING: {
      size_t n = 0;
      const char *s = lua_tolstring(L, idx, &n);
      return json_object_new_string_len(s, (int)n);
    }
    case LUA_TTABLE: {
      const void *ptr = lua_topointer(L, idx);
      for(int i = 0; i < st->depth; i++) {
        if(st->stack[i] == ptr) { l2j_err(st, "cannot serialize a cyclic table"); return NULL; }
      }
      if(st->depth >= 64) { l2j_err(st, "table nesting is too deep"); return NULL; }
      st->stack[st->depth++] = ptr;
      int len = (int)lua_objlen(L, idx);
      int count = 0, array_ok = (len > 0);
      lua_pushnil(L);
      while(lua_next(L, idx) != 0) {
        count++;
        if(array_ok) {
          if(lua_type(L, -2) == LUA_TNUMBER) {
            double k = (double)lua_tonumber(L, -2);
            if(floor(k) != k || k < 1 || k > len) array_ok = 0;
          } else array_ok = 0;
        }
        lua_pop(L, 1);
      }
      if(array_ok && count == len) {
        json_object *arr = json_object_new_array();
        for(int i = 1; i <= len; i++) {
          lua_rawgeti(L, idx, i);
          json_object *v = lua2json(st, -1);
          lua_pop(L, 1);
          if(!v) { json_object_put(arr); st->depth--; lua_settop(L, base); return NULL; }
          json_object_array_add(arr, v);
        }
        st->depth--;
        return arr;
      }
      KV *kvs = 0; size_t nkv = 0, cap = 0;
      lua_pushnil(L);
      while(lua_next(L, idx) != 0) {
        /* key at -2, value at -1 */
        int kt = lua_type(L, -2);
        char *ks = 0;
        if(kt == LUA_TSTRING) {
          size_t kl = 0; const char *s = lua_tolstring(L, -2, &kl);
          ks = xstrndup(s, kl);
        } else if(kt == LUA_TNUMBER) {
          char tmp[64];
          double d = (double)lua_tonumber(L, -2);
          if(floor(d) == d) snprintf(tmp, sizeof tmp, "%lld", (long long)d);
          else snprintf(tmp, sizeof tmp, "%.14g", d);
          ks = xstrdup(tmp);
        } else {
          l2j_err(st, "object keys must be strings or numbers");
          lua_pop(L, 1);
          lua_settop(L, base);
          for(size_t i = 0; i < nkv; i++) { free(kvs[i].key); json_object_put(kvs[i].val); }
          free(kvs);
          st->depth--;
          return NULL;
        }
        json_object *v = lua2json(st, -1);
        lua_pop(L, 1);
        if(!v) {
          free(ks);
          lua_settop(L, base);
          for(size_t i = 0; i < nkv; i++) { free(kvs[i].key); json_object_put(kvs[i].val); }
          free(kvs);
          st->depth--;
          return NULL;
        }
        if(nkv == cap) { cap = cap ? cap * 2 : 8; kvs = realloc(kvs, cap * sizeof *kvs); }
        kvs[nkv].key = ks;
        kvs[nkv].val = v;
        nkv++;
      }
      qsort(kvs, nkv, sizeof *kvs, kv_cmp);
      json_object *obj = json_object_new_object();
      for(size_t i = 0; i < nkv; i++) {
        json_object_object_add(obj, kvs[i].key, kvs[i].val);
        free(kvs[i].key);
      }
      free(kvs);
      st->depth--;
      return obj;
    }
    default:
      l2j_err(st, "cannot serialize %s to JSON", lua_typename(L, type));
      return NULL;
  }
}

static void json_to_lua(lua_State *L, json_object *o, int depth) {
  if(!o || depth > 64) { lua_pushnil(L); return; }
  switch(json_object_get_type(o)) {
    case json_type_null: lua_pushnil(L); break;
    case json_type_boolean: lua_pushboolean(L, json_object_get_boolean(o)); break;
    case json_type_int: lua_pushnumber(L, (lua_Number)json_object_get_int64(o)); break;
    case json_type_double: lua_pushnumber(L, (lua_Number)json_object_get_double(o)); break;
    case json_type_string: {
      const char *s = json_object_get_string(o);
      lua_pushlstring(L, s, (size_t)json_object_get_string_len(o));
      break;
    }
    case json_type_array: {
      int n = (int)json_object_array_length(o);
      lua_createtable(L, n, 0);
      for(int i = 0; i < n; i++) {
        json_to_lua(L, json_object_array_get_idx(o, i), depth + 1);
        lua_rawseti(L, -2, i + 1);
      }
      break;
    }
    case json_type_object: {
      lua_newtable(L);
      json_object_object_foreach(o, key, val) {
        json_to_lua(L, val, depth + 1);
        lua_setfield(L, -2, key);
      }
      break;
    }
    default: lua_pushnil(L); break;
  }
}

static int lua_json_string_safe(lua_State *L, int idx, char **out, char **err) {
  *out = 0; if(err) *err = 0;
  L2J st; memset(&st, 0, sizeof st); st.L = L;
  json_object *o = lua2json(&st, idx);
  if(!o) {
    if(err) *err = xstrdup(st.err[0] ? st.err : "cannot serialize value");
    return -1;
  }
  const char *s = json_object_to_json_string_ext(o, JSON_PLAIN);
  *out = xstrdup(s ? s : "null");
  json_object_put(o);
  return 0;
}

static char *lua_value_to_json_string(lua_State *L, int idx, CM *cm) {
  char *out = 0, *err = 0;
  if(lua_json_string_safe(L, idx, &out, &err) != 0) {
    lua_pushstring(L, err ? err : "cannot serialize value");
    free(err);
    lua_error(L);
    return 0;
  }
  (void)cm;
  return out;
}

/* ------------------------------------------------------------------------- */
/* Output and call tracking helpers                                          */

static int cm_add_item_raw(CM *cm, const char *s, size_t n) {
  if(cm->out_calls >= CM_MAX_OUTPUT_ITEMS) {
    cm->error_kind = CM_ERR_OUTPUT;
    snprintf(cm->out_err, sizeof cm->out_err, "Output limit exceeded: more than %d output items", CM_MAX_OUTPUT_ITEMS);
    return -1;
  }
  if(cm->out_chars + n > CM_MAX_OUTPUT_CHARS) {
    cm->error_kind = CM_ERR_OUTPUT;
    snprintf(cm->out_err, sizeof cm->out_err, "Output limit exceeded: more than %u characters of output", CM_MAX_OUTPUT_CHARS);
    return -1;
  }
  if(cm->nitems == cm->cap_items) {
    cm->cap_items = cm->cap_items ? cm->cap_items * 2 : 8;
    cm->items = realloc(cm->items, cm->cap_items * sizeof *cm->items);
  }
  cm->items[cm->nitems].data = xstrndup(s, n);
  cm->items[cm->nitems].len = n;
  cm->nitems++;
  cm->out_chars += n;
  cm->out_calls++;
  return 0;
}
static void cm_add_item(lua_State *L, CM *cm, const char *s, size_t n) {
  if(cm_add_item_raw(cm, s, n) != 0) luaL_error(L, "%s", cm->out_err);
}

static void cm_add_console(lua_State *L, CM *cm, const char *s, size_t n) {
  if(cm->out_calls >= CM_MAX_OUTPUT_ITEMS) {
    cm->error_kind = CM_ERR_OUTPUT;
    luaL_error(L, "Output limit exceeded: more than %d output items", CM_MAX_OUTPUT_ITEMS);
  }
  if(cm->out_chars + n > CM_MAX_OUTPUT_CHARS) {
    cm->error_kind = CM_ERR_OUTPUT;
    luaL_error(L, "Output limit exceeded: more than %u characters of output", CM_MAX_OUTPUT_CHARS);
  }
  ba(&cm->console, s, n);
  ba(&cm->console, "\n", 1);
  cm->console_calls++;
  cm->out_chars += n;
  cm->out_calls++;
}

static void cm_record_call(CM *cm, const char *name, int ok) {
  if(cm->ncalls == cm->cap_calls) {
    cm->cap_calls = cm->cap_calls ? cm->cap_calls * 2 : 8;
    cm->calls = realloc(cm->calls, cm->cap_calls * sizeof *cm->calls);
  }
  cm->calls[cm->ncalls].name = xstrdup(name);
  cm->calls[cm->ncalls].ok = ok;
  cm->ncalls++;
}

/* ------------------------------------------------------------------------- */
/* Script globals                                                            */

static int l_text(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check(L, cm);
  if(lua_gettop(L) < 1 || lua_isnil(L, 1)) return 0;
  if(lua_type(L, 1) == LUA_TSTRING) {
    size_t n = 0; const char *s = lua_tolstring(L, 1, &n);
    cm_add_item(L, cm, s, n);
  } else {
    char *js = lua_value_to_json_string(L, 1, cm);
    cm_add_item(L, cm, js, strlen(js));
    free(js);
  }
  return 0;
}

static void console_join(lua_State *L, int from, BUF *out) {
  int n = lua_gettop(L);
  for(int i = from; i <= n; i++) {
    if(i > from) ba(out, " ", 1);
    int t = lua_type(L, i);
    if(t == LUA_TSTRING) {
      size_t len = 0; const char *s = lua_tolstring(L, i, &len);
      ba(out, s, len);
    } else if(t == LUA_TNIL) {
      bs(out, "nil");
    } else if(t == LUA_TBOOLEAN) {
      bs(out, lua_toboolean(L, i) ? "true" : "false");
    } else if(t == LUA_TNUMBER) {
      char tmp[64];
      double d = (double)lua_tonumber(L, i);
      if(floor(d) == d && d >= -9007199254740992.0 && d <= 9007199254740992.0)
        snprintf(tmp, sizeof tmp, "%lld", (long long)d);
      else snprintf(tmp, sizeof tmp, "%.14g", d);
      bs(out, tmp);
    } else if(t == LUA_TTABLE) {
      L2J st; memset(&st, 0, sizeof st); st.L = L;
      json_object *o = lua2json(&st, i);
      if(o) {
        const char *js = json_object_to_json_string_ext(o, JSON_PLAIN);
        bs(out, js ? js : "null");
        json_object_put(o);
      } else {
        bs(out, "<table>");
      }
    } else if(t == LUA_TFUNCTION) {
      bs(out, "<function>");
    } else {
      bs(out, lua_typename(L, t));
    }
  }
}

static int l_console(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check(L, cm);
  BUF b; bg(&b);
  console_join(L, 1, &b);
  cm_add_console(L, cm, b.p ? b.p : "", b.n);
  bfree(&b);
  return 0;
}

static int l_exit(lua_State *L) {
  CM *cm = cm_up(L);
  if(!cm) { lua_pushnil(L); return 0; }
  cm->exited = 1;
  luaL_error(L, "__soloua_exit__");
  return 0;
}

static int l_store(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check(L, cm);
  if(lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TSTRING)
    return luaL_error(L, "store() expects a string key");
  const char *key = lua_tostring(L, 1);
  if(!cm->store) cm->store = json_object_new_object();
  if(lua_gettop(L) < 2 || lua_isnil(L, 2)) {
    json_object_object_del(cm->store, key);
    cm->store_dirty = 1;
    return 0;
  }
  L2J st; memset(&st, 0, sizeof st); st.L = L;
  json_object *val = lua2json(&st, 2);
  if(!val) return luaL_error(L, "store() cannot serialize value: %s", st.err);
  const char *vs = json_object_to_json_string_ext(val, JSON_PLAIN);
  size_t vlen = vs ? strlen(vs) : 0;
  if(vlen > CM_MAX_STORE_VALUE) {
    json_object_put(val);
    return luaL_error(L, "store() value exceeds %d characters of JSON", CM_MAX_STORE_VALUE);
  }
  json_object *old = G(cm->store, key);
  if(old) json_object_get(old);
  json_object_object_add(cm->store, key, val);
  const char *all = json_object_to_json_string_ext(cm->store, JSON_PLAIN);
  if(all && strlen(all) > CM_MAX_STORE_TOTAL) {
    if(old) json_object_object_add(cm->store, key, old);
    else json_object_object_del(cm->store, key);
    return luaL_error(L, "store() total size exceeds %d characters of JSON", CM_MAX_STORE_TOTAL);
  }
  if(old) json_object_put(old);
  cm->store_dirty = 1;
  return 0;
}

static int l_load_store(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check(L, cm);
  if(lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TSTRING)
    return luaL_error(L, "load() expects a string key");
  const char *key = lua_tostring(L, 1);
  json_object *v = cm->store ? G(cm->store, key) : 0;
  if(!v) { lua_pushnil(L); return 1; }
  json_to_lua(L, v, 0);
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Tool declarations and discovery                                           */

static void schema_type(json_object *sch, int depth, BUF *out);

static int schema_required(json_object *sch, const char *name) {
  json_object *req = G(sch, "required");
  if(!req || json_object_get_type(req) != json_type_array) return 0;
  for(size_t i = 0; i < json_object_array_length(req); i++) {
    json_object *it = json_object_array_get_idx(req, (int)i);
    if(it && json_object_get_type(it) == json_type_string && !strcmp(json_object_get_string(it), name)) return 1;
  }
  return 0;
}

static void schema_type(json_object *sch, int depth, BUF *out) {
  if(!sch || depth > 8) { bs(out, "any"); return; }
  const char *t = GS(sch, "type");
  if(!t) { bs(out, "any"); return; }
  if(!strcmp(t, "object")) {
    json_object *props = G(sch, "properties");
    if(!props || json_object_get_type(props) != json_type_object) { bs(out, "{}"); return; }
    bs(out, "{ ");
    int first = 1;
    json_object_object_foreach(props, k, v) {
      if(!first) bs(out, ", ");
      first = 0;
      bs(out, k);
      if(!schema_required(sch, k)) bs(out, "?");
      bs(out, ": ");
      schema_type(v, depth + 1, out);
    }
    bs(out, " }");
  } else if(!strcmp(t, "array")) {
    json_object *items = G(sch, "items");
    schema_type(items, depth + 1, out);
    bs(out, "[]");
  } else if(!strcmp(t, "string")) bs(out, "string");
  else if(!strcmp(t, "number") || !strcmp(t, "integer")) bs(out, "number");
  else if(!strcmp(t, "boolean")) bs(out, "boolean");
  else bs(out, t);
}

static char *tool_type_string(const TOOL_DEF *d) {
  json_object *sch = json_tokener_parse(d->params_json);
  BUF b; bg(&b);
  schema_type(sch, 0, &b);
  if(sch) json_object_put(sch);
  return b.p ? b.p : xstrdup("{}");
}

char *codemode_declaration(const TOOL_DEF *d) {
  BUF b; bg(&b);
  const char *desc = d->description ? d->description : "";
  const char *p = desc;
  while(*p) {
    const char *nl = strchr(p, '\n');
    size_t ll = nl ? (size_t)(nl - p) : strlen(p);
    if(ll > 0) { bs(&b, "-- "); ba(&b, p, ll); }
    else bs(&b, "--");
    ba(&b, "\n", 1);
    if(!nl) break;
    p = nl + 1;
  }
  if(d->guidelines && *d->guidelines) {
    const char *g = d->guidelines;
    while(*g) {
      const char *nl = strchr(g, '\n');
      size_t ll = nl ? (size_t)(nl - g) : strlen(g);
      if(ll > 0) { bs(&b, "-- - "); ba(&b, g, ll); ba(&b, "\n", 1); }
      if(!nl) break;
      g = nl + 1;
    }
  }
  char *ty = tool_type_string(d);
  const char *ot = d->output_type ? d->output_type : "string";
  bf(&b, "tools.%s(args: %s): %s", d->name, ty, ot);
  free(ty);
  return b.p ? b.p : xstrdup("");
}

static void comparable_name(const char *s, char *out, size_t n) {
  size_t j = 0;
  for(; *s && j + 1 < n; s++) {
    if(isalnum((unsigned char)*s)) out[j++] = (char)tolower((unsigned char)*s);
  }
  out[j] = 0;
}

static const TOOL_DEF *callable_find_loose(const char *name) {
  if(!name) return NULL;
  if(!strncmp(name, "tools.", 6)) name += 6;
  const TOOL_DEF *exact = tool_find(name);
  if(exact && strcmp(exact->name, "codemode") != 0) return exact;
  char want[128]; comparable_name(name, want, sizeof want);
  if(!*want) return NULL;
  const TOOL_DEF *found = NULL;
  int count = 0;
  for(int i = 0; i < tool_def_count(); i++) {
    const TOOL_DEF *d = tool_def_at(i);
    if(!strcmp(d->name, "codemode")) continue;
    char c[128]; comparable_name(d->name, c, sizeof c);
    if(!strcmp(c, want)) { found = d; count++; }
  }
  return count == 1 ? found : NULL;
}

/* Simple BM25-ish ranking for the small built-in tool set. */
static int search_hits(const char *query, int limit, const TOOL_DEF **hits, int max_hits) {
  char q[512];
  snprintf(q, sizeof q, "%s", query ? query : "");
  for(char *p = q; *p; p++) *p = (char)tolower((unsigned char)*p);
  /* tokens */
  char *tokens[32]; int ntok = 0;
  char *save = 0;
  for(char *t = strtok_r(q, " \t\r\n,.;:/\\|_-", &save); t && ntok < 32; t = strtok_r(NULL, " \t\r\n,.;:/\\|_-", &save))
    tokens[ntok++] = t;
  typedef struct { const TOOL_DEF *d; double score; int idx; } HIT;
  HIT list[64]; int n = 0;
  for(int i = 0; i < tool_def_count() && n < 64; i++) {
    const TOOL_DEF *d = tool_def_at(i);
    if(!strcmp(d->name, "codemode")) continue;
    char name[128], desc[4096], params[4096], guide[2048];
    snprintf(name, sizeof name, "%s", d->name);
    snprintf(desc, sizeof desc, "%s", d->description ? d->description : "");
    snprintf(params, sizeof params, "%s", d->params_json ? d->params_json : "");
    snprintf(guide, sizeof guide, "%s", d->guidelines ? d->guidelines : "");
    for(char *p = name; *p; p++) *p = (char)tolower((unsigned char)*p);
    for(char *p = desc; *p; p++) *p = (char)tolower((unsigned char)*p);
    for(char *p = params; *p; p++) *p = (char)tolower((unsigned char)*p);
    for(char *p = guide; *p; p++) *p = (char)tolower((unsigned char)*p);
    double score = 0;
    if(ntok == 0) score = 1;
    for(int t = 0; t < ntok; t++) {
      const char *tok = tokens[t];
      if(strstr(name, tok)) score += 10;
      if(strstr(desc, tok)) score += 2;
      if(strstr(params, tok)) score += 1;
      if(strstr(guide, tok)) score += 1;
    }
    if(score > 0) { list[n].d = d; list[n].score = score; list[n].idx = i; n++; }
  }
  /* sort descending score, then original order */
  for(int i = 0; i < n; i++) {
    for(int j = i + 1; j < n; j++) {
      if(list[j].score > list[i].score || (list[j].score == list[i].score && list[j].idx < list[i].idx)) {
        HIT tmp = list[i]; list[i] = list[j]; list[j] = tmp;
      }
    }
  }
  if(limit > max_hits) limit = max_hits;
  if(limit > n) limit = n;
  for(int i = 0; i < limit; i++) hits[i] = list[i].d;
  return limit;
}

static char *first_sentence(const char *s) {
  if(!s) return xstrdup("");
  const char *end = s;
  while(*end) {
    if(*end == '\n') break;
    if(*end == '.' && (end[1] == ' ' || end[1] == '\n' || end[1] == 0)) { end++; break; }
    end++;
  }
  return xstrndup(s, (size_t)(end - s));
}

static void search_answer(const char *query, const TOOL_DEF **hits, int n, BUF *out) {
  if(n == 0) {
    bf(out, "// nothing matches \"%s\"", query ? query : "");
    return;
  }
  bf(out, "// best matches for \"%s\"", query ? query : "");
  ba(out, "\n", 1);
  for(int i = 0; i < n; i++) {
    if(i > 0) ba(out, "\n", 1);
    if(i < 2) {
      char *decl = codemode_declaration(hits[i]);
      bs(out, decl);
      free(decl);
    } else {
      char *ty = tool_type_string(hits[i]);
      char *fs = first_sentence(hits[i]->description);
      bf(out, "%s(%s) -- %s", hits[i]->name, ty, fs);
      free(ty); free(fs);
    }
  }
}

static int l_api(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check(L, cm);
  int nargs = lua_gettop(L);
  if(nargs == 0) return luaL_error(L, "api() expects a tool name, namespace, or { query = \"...\" }");
  BUF out; bg(&out);
  for(int i = 1; i <= nargs; i++) {
    if(out.n > 0) ba(&out, "\n\n", 2);
    int t = lua_type(L, i);
    if(t == LUA_TSTRING) {
      const char *s = lua_tostring(L, i);
      const TOOL_DEF *d = callable_find_loose(s);
      if(d) {
        char *decl = codemode_declaration(d);
        bs(&out, decl);
        free(decl);
      } else {
        const TOOL_DEF *hits[16];
        int n = search_hits(s, 6, hits, 16);
        search_answer(s, hits, n, &out);
      }
    } else if(t == LUA_TTABLE) {
      int query_idx = 0, limit = 6;
      lua_getfield(L, i, "query");
      if(lua_type(L, -1) == LUA_TSTRING) { query_idx = lua_gettop(L); }
      lua_getfield(L, i, "limit");
      if(lua_isnumber(L, -1)) {
        int li = (int)lua_tonumber(L, -1);
        if(li > 0) limit = li;
      }
      lua_pop(L, 1);
      if(query_idx) {
        const char *q = lua_tostring(L, query_idx);
        const TOOL_DEF *hits[32];
        int n = search_hits(q, limit, hits, 32);
        search_answer(q, hits, n, &out);
      } else {
        lua_getfield(L, i, "namespace");
        if(lua_type(L, -1) == LUA_TSTRING) {
          bf(&out, "// no namespace named \"%s\"", lua_tostring(L, -1));
        } else {
          bs(&out, "// api() expects a query string in the table, e.g. api({ query = \"read\" })");
        }
      }
      lua_pop(L, 1);
      if(query_idx) { /* value still above? it was below? clean by stack reset below */ }
      lua_settop(L, nargs);
    } else {
      luaL_error(L, "api() arguments must be strings or { query = \"...\" } tables");
    }
  }
  lua_pushlstring(L, out.p ? out.p : "", out.n);
  bfree(&out);
  return 1;
}

static int l_searchTools(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check(L, cm);
  if(lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TSTRING)
    return luaL_error(L, "searchTools() expects a query string");
  const char *query = lua_tostring(L, 1);
  int limit = 8;
  if(lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
    if(lua_type(L, 2) != LUA_TTABLE)
      return luaL_error(L, "searchTools() options must be a table");
    lua_getfield(L, 2, "limit");
    if(!lua_isnil(L, -1)) {
      if(lua_type(L, -1) != LUA_TNUMBER) return luaL_error(L, "searchTools() limit must be a positive integer");
      int v = (int)lua_tonumber(L, -1);
      if(v <= 0) return luaL_error(L, "searchTools() limit must be a positive integer");
      limit = v;
    }
    lua_pop(L, 1);
    lua_getfield(L, 2, "namespace");
    if(!lua_isnil(L, -1)) {
      if(lua_type(L, -1) != LUA_TSTRING) return luaL_error(L, "searchTools() namespace must be a string");
      const char *ns = lua_tostring(L, -1);
      if(*ns) {
        lua_pop(L, 1);
        lua_newtable(L);
        return 1;
      }
    }
    lua_pop(L, 1);
  }
  const TOOL_DEF *hits[64];
  int n = search_hits(query, limit, hits, 64);
  lua_createtable(L, n, 0);
  for(int i = 0; i < n; i++) {
    lua_createtable(L, 0, 2);
    lua_pushstring(L, hits[i]->name);
    lua_setfield(L, -2, "name");
    char *decl = codemode_declaration(hits[i]);
    lua_pushstring(L, decl);
    free(decl);
    lua_setfield(L, -2, "description");
    lua_rawseti(L, -2, i + 1);
  }
  return 1;
}

static int l_describeTool(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check(L, cm);
  if(lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TSTRING)
    return luaL_error(L, "describeTool() expects a tool name");
  const TOOL_DEF *d = callable_find_loose(lua_tostring(L, 1));
  if(!d) { lua_pushnil(L); return 1; }
  char *decl = codemode_declaration(d);
  lua_pushstring(L, decl);
  free(decl);
  return 1;
}

static int l_describeNamespace(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check(L, cm);
  if(lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TSTRING)
    return luaL_error(L, "describeNamespace() expects a namespace name");
  lua_pushnil(L);
  return 1;
}

/* ------------------------------------------------------------------------- */
/* tools.<name>()                                                            */

static int l_tool_call(lua_State *L) {
  CM *cm = cm_up(L);
  const char *name = lua_tostring(L, lua_upvalueindex(2));
  cm_check(L, cm);
  json_object *args = 0;
  if(lua_gettop(L) >= 1 && !lua_isnil(L, 1)) {
    if(lua_type(L, 1) != LUA_TTABLE)
      return luaL_error(L, "tools.%s expects a table of arguments", name);
    L2J st; memset(&st, 0, sizeof st); st.L = L;
    args = lua2json(&st, 1);
    if(!args) return luaL_error(L, "tools.%s: %s", name, st.err);
    if(json_object_get_type(args) != json_type_object) {
      json_object_put(args);
      return luaL_error(L, "tools.%s expects a table of arguments", name);
    }
  } else {
    args = json_object_new_object();
  }
  /* Keep the script's deadline hard, including a blocking bash tool call. */
  int is_bash = !strcmp(name, "bash");
  if(is_bash && cm->deadline > 0) {
    double rem = cm->deadline - now_mono();
    if(rem <= 0) {
      cm_record_call(cm, name, 0);
      json_object_put(args);
      cm->error_kind = CM_ERR_TIMEOUT;
      luaL_error(L, "Execution timed out after %d ms", cm->timeout_ms);
    }
    double cur = G(args, "timeout") ? GD(args, "timeout", 0) : 0;
    if(!G(args, "timeout") || cur <= 0 || cur > rem) {
      const char *js = json_object_to_json_string_ext(args, JSON_PLAIN);
      json_object *copy = js ? json_tokener_parse(js) : 0;
      if(copy && json_object_get_type(copy) == json_type_object) {
        if(G(copy, "timeout")) json_object_object_del(copy, "timeout");
        A(copy, "timeout", D(rem));
        json_object_put(args);
        args = copy;
      } else if(copy) json_object_put(copy);
    }
  }
  cm_check(L, cm);
  TOOLRES res;
  tool_execute(name, args, &res, 1);
  json_object_put(args);
  int bash_deadline_hit = is_bash && cm->deadline > 0 && res.is_error && !res.structured &&
      res.text && strstr(res.text, "Command timed out after") && now_mono() >= cm->deadline;
  cm_record_call(cm, name, res.is_error ? 0 : 1);
  if(bash_deadline_hit) {
    cm->error_kind = CM_ERR_TIMEOUT;
    toolres_free(&res);
    luaL_error(L, "Execution timed out after %d ms", cm->timeout_ms);
  }
  cm_check(L, cm);
  if(res.is_error && !res.structured) {
    const char *msg = res.text ? res.text : "tool failed";
    lua_pushstring(L, msg);
    toolres_free(&res);
    return lua_error(L);
  }
  if(res.structured) {
    json_to_lua(L, res.structured, 0);
  } else {
    lua_pushstring(L, res.text ? res.text : "");
  }
  toolres_free(&res);
  return 1;
}

static int l_tools_index(lua_State *L) {
  (void)cm_up(L);
  if(lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
  const char *key = lua_tostring(L, 2);
  const TOOL_DEF *d = callable_find_loose(key);
  if(d) {
    lua_getfield(L, 1, d->name);
    return 1;
  }
  if(!strcmp(key, "codemode") || !strcmp(key, "Codemode"))
    return luaL_error(L, "tools.codemode is not available: scripts cannot start other codemode scripts");
  return luaL_error(L, "Unknown tool \"%s\". Available tools: read, write, edit, bash, grep, find, ls", key);
}

/* ------------------------------------------------------------------------- */
/* Source options parsing                                                    */

/* Returns pointer to the "@options:" directive body if line is an options line, else NULL. */
static const char *options_directive(const char *line, size_t len) {
  size_t i = 0;
  while(i < len && (line[i] == ' ' || line[i] == '\t')) i++;
  if(i + 1 < len && line[i] == '-' && line[i + 1] == '-') i += 2;
  else if(i + 1 < len && line[i] == '/' && line[i + 1] == '/') i += 2;
  else return NULL;
  while(i < len && (line[i] == ' ' || line[i] == '\t')) i++;
  const char *tag = "@options:";
  size_t tl = strlen(tag);
  if(i + tl > len || strncmp(line + i, tag, tl) != 0) return NULL;
  i += tl;
  return line + i;
}

static int parse_source(const char *input, const char **code_out, int *max_tokens_out,
                        int *timeout_ms_out, char **err_out) {
  *max_tokens_out = DEFAULT_MAX_OUTPUT_TOKENS;
  *timeout_ms_out = 0;
  *err_out = 0;
  *code_out = input;
  const char *p = input;
  while(*p && isspace((unsigned char)*p)) p++;
  if(!*p) {
    *err_out = xstrdup("Expected Lua source text (non-empty). Provide LuaJIT only, optionally with a first line `-- @options: {\"max_output_tokens\": 1000}`.");
    return -1;
  }
  const char *nl = strchr(input, '\n');
  size_t first_len = nl ? (size_t)(nl - input) : strlen(input);
  /* Misplaced options line after line 1. */
  {
    int lineno = 1;
    const char *lp = nl ? nl + 1 : 0;
    while(lp) {
      lineno++;
      const char *le = strchr(lp, '\n');
      size_t ll = le ? (size_t)(le - lp) : strlen(lp);
      if(options_directive(lp, ll)) {
        BUF b; bg(&b);
        bf(&b, "The -- @options: line must be the first line of the input; found one on line %d", lineno);
        *err_out = b.p;
        return -1;
      }
      lp = le ? le + 1 : 0;
    }
  }
  const char *dir = options_directive(input, first_len);
  if(!dir) return 0;
  if(!nl) {
    *err_out = xstrdup("The @options line must be followed by Lua source on subsequent lines");
    return -1;
  }
  const char *rest = nl; /* include the newline so Lua line numbers match the source */
  const char *code = nl + 1;
  const char *q = code;
  while(*q && isspace((unsigned char)*q)) q++;
  if(!*q) {
    *err_out = xstrdup("The @options line must be followed by Lua source on subsequent lines");
    return -1;
  }
  size_t dlen = first_len - (size_t)(dir - input);
  while(dlen > 0 && isspace((unsigned char)dir[dlen - 1])) dlen--;
  if(dlen == 0) {
    *err_out = xstrdup("@options must be a JSON object with supported fields `max_output_tokens` and `timeout_ms`");
    return -1;
  }
  char *djson = xstrndup(dir, dlen);
  json_object *o = json_tokener_parse(djson);
  if(!o) {
    BUF b; bg(&b);
    bf(&b, "@options must be valid JSON with supported fields `max_output_tokens` and `timeout_ms`: %s", djson);
    *err_out = b.p;
    free(djson);
    return -1;
  }
  free(djson);
  if(json_object_get_type(o) != json_type_object) {
    json_object_put(o);
    *err_out = xstrdup("@options must be a JSON object with supported fields `max_output_tokens` and `timeout_ms`");
    return -1;
  }
  json_object_object_foreach(o, key, val) {
    (void)val;
    if(strcmp(key, "max_output_tokens") && strcmp(key, "timeout_ms")) {
      BUF b; bg(&b);
      bf(&b, "@options only supports `max_output_tokens` and `timeout_ms`; got `%s`", key);
      *err_out = b.p;
      json_object_put(o);
      return -1;
    }
  }
  json_object *mo = G(o, "max_output_tokens");
  if(mo) {
    if(json_object_get_type(mo) != json_type_int || json_object_get_int64(mo) < 0) {
      json_object_put(o);
      *err_out = xstrdup("@options field `max_output_tokens` must be a non-negative safe integer");
      return -1;
    }
    int64_t v = json_object_get_int64(mo);
    if(v > 9007199254740991LL) {
      json_object_put(o);
      *err_out = xstrdup("@options field `max_output_tokens` must be a non-negative safe integer");
      return -1;
    }
    if(v > 2000000000LL) v = 2000000000LL;
    *max_tokens_out = (int)v;
  }
  json_object *to = G(o, "timeout_ms");
  if(to) {
    if(json_object_get_type(to) != json_type_int || json_object_get_int64(to) <= 0 || json_object_get_int64(to) > 2147483647LL) {
      json_object_put(o);
      *err_out = xstrdup("@options field `timeout_ms` must be a positive integer up to 2147483647");
      return -1;
    }
    *timeout_ms_out = (int)json_object_get_int64(to);
  }
  json_object_put(o);
  *code_out = rest;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Environment                                                               */

static void set_cfunc(lua_State *L, int env, CM *cm, const char *name, lua_CFunction fn) {
  lua_pushlightuserdata(L, cm);
  lua_pushcclosure(L, fn, 1);
  lua_setfield(L, env, name);
}

static void build_env(lua_State *L, CM *cm) {
  luaL_openlibs(L);
  /* Disable the JIT engine: count hooks (timeouts, Ctrl-C) must fire in every loop. */
  lua_getglobal(L, "jit");
  if(lua_istable(L, -1)) {
    lua_getfield(L, -1, "off");
    if(lua_isfunction(L, -1)) lua_call(L, 0, 0);
    else lua_pop(L, 1);
  }
  lua_pop(L, 1);
  lua_newtable(L);
  int env = lua_gettop(L);
  static const char *safe_base[] = {
    "assert", "error", "ipairs", "next", "pairs", "pcall", "rawequal", "rawget", "rawset",
    "select", "setmetatable", "getmetatable", "tonumber", "tostring", "type", "unpack", "xpcall", NULL
  };
  for(int i = 0; safe_base[i]; i++) {
    lua_getglobal(L, safe_base[i]);
    if(!lua_isnil(L, -1)) lua_setfield(L, env, safe_base[i]);
    else lua_pop(L, 1);
  }
  static const char *libs[] = { "string", "table", "math", "bit", NULL };
  for(int i = 0; libs[i]; i++) {
    lua_getglobal(L, libs[i]);
    if(lua_isnil(L, -1)) {
      lua_pop(L, 1);
      if(!strcmp(libs[i], "bit")) {
        lua_pushcfunction(L, luaopen_bit);
        lua_call(L, 0, 1);
        lua_setfield(L, env, "bit");
      }
    } else lua_setfield(L, env, libs[i]);
  }
  /* Remove string.dump: bytecode cannot be loaded anyway, keep the surface small. */
  lua_getfield(L, env, "string");
  if(lua_istable(L, -1)) { lua_pushnil(L); lua_setfield(L, -2, "dump"); }
  lua_pop(L, 1);

  lua_pushliteral(L, "LuaJIT (sandboxed)");
  lua_setfield(L, env, "_VERSION");
  lua_pushvalue(L, env);
  lua_setfield(L, env, "_G");

  set_cfunc(L, env, cm, "text", l_text);
  set_cfunc(L, env, cm, "print", l_console);
  set_cfunc(L, env, cm, "exit", l_exit);
  set_cfunc(L, env, cm, "store", l_store);
  set_cfunc(L, env, cm, "load", l_load_store);
  set_cfunc(L, env, cm, "api", l_api);
  set_cfunc(L, env, cm, "searchTools", l_searchTools);
  set_cfunc(L, env, cm, "describeTool", l_describeTool);
  set_cfunc(L, env, cm, "describeNamespace", l_describeNamespace);

  /* console table */
  lua_newtable(L);
  static const char *levels[] = { "log", "info", "warn", "error", "debug", NULL };
  for(int i = 0; levels[i]; i++) {
    lua_pushlightuserdata(L, cm);
    lua_pushcclosure(L, l_console, 1);
    lua_setfield(L, -2, levels[i]);
  }
  lua_setfield(L, env, "console");

  /* tools table with a case/punctuation-fallback metatable */
  lua_newtable(L);
  for(int i = 0; i < tool_def_count(); i++) {
    const TOOL_DEF *d = tool_def_at(i);
    if(!strcmp(d->name, "codemode")) continue;
    lua_pushlightuserdata(L, cm);
    lua_pushstring(L, d->name);
    lua_pushcclosure(L, l_tool_call, 2);
    lua_setfield(L, -2, d->name);
  }
  lua_newtable(L);
  lua_pushlightuserdata(L, cm);
  lua_pushcclosure(L, l_tools_index, 1);
  lua_setfield(L, -2, "__index");
  lua_setmetatable(L, -2);
  lua_setfield(L, env, "tools");

  /* ALL_TOOLS */
  lua_newtable(L);
  int idx = 1;
  for(int i = 0; i < tool_def_count(); i++) {
    const TOOL_DEF *d = tool_def_at(i);
    if(!strcmp(d->name, "codemode")) continue;
    lua_createtable(L, 0, 2);
    lua_pushstring(L, d->name);
    lua_setfield(L, -2, "name");
    char *decl = codemode_declaration(d);
    lua_pushstring(L, decl);
    free(decl);
    lua_setfield(L, -2, "description");
    lua_rawseti(L, -2, idx++);
  }
  lua_setfield(L, env, "ALL_TOOLS");
}

static int cm_msghandler(lua_State *L) {
  const char *msg = 0;
  if(lua_type(L, 1) == LUA_TSTRING) {
    msg = lua_tostring(L, 1);
  } else {
    char *js = 0, *err = 0;
    if(lua_json_string_safe(L, 1, &js, &err) == 0 && js) {
      lua_pushstring(L, js);
      msg = lua_tostring(L, -1);
    } else {
      msg = "(error object is not a string)";
    }
    free(js);
    free(err);
  }
  luaL_traceback(L, L, msg, 1);
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Formatting helpers                                                        */

static void append_error_and_summary(BUF *out, CM *cm, const char *error, int include_summary) {
  if(out->n > 0 && out->p[out->n - 1] != '\n') ba(out, "\n", 1);
  bs(out, "Script error:\n");
  bs(out, error && *error ? error : "unknown error");
  if(include_summary) {
    ba(out, "\n\n", 2);
    if(cm->ncalls == 0) bs(out, "No tool calls were made.");
    else {
      bs(out, "Tool calls made before the failure (they are not undone): ");
      for(size_t i = 0; i < cm->ncalls; i++) {
        if(i > 0) bs(out, ", ");
        bf(out, "%s (%s)", cm->calls[i].name, cm->calls[i].ok ? "ok" : "error");
      }
    }
  }
}

static void truncate_combined(const char *combined, size_t len, int max_tokens, BUF *out) {
  size_t budget = (size_t)max_tokens * 4;
  if(max_tokens < 0) budget = 0;
  if(len <= budget) { ba(out, combined, len); return; }
  size_t head_len = budget / 2;
  size_t tail_len = budget - head_len;
  if(head_len > len) head_len = len;
  if(tail_len > len - head_len) tail_len = len - head_len;
  size_t removed = len - head_len - tail_len;
  char *save_err = 0;
  char *path = save_temp_file("soloua-codemode", ".txt", combined, len, &save_err);
  int total_lines = 1;
  for(size_t i = 0; i < len; i++) if(combined[i] == '\n') total_lines++;
  bf(out, "Warning: truncated output (original token count: %zu)\nTotal output lines: %d\n\n",
     (len + 3) / 4, total_lines);
  ba(out, combined, head_len);
  bf(out, "…%zu tokens truncated…", (removed + 3) / 4);
  if(tail_len) ba(out, combined + len - tail_len, tail_len);
  if(path) {
    bf(out, "\n\n[Full output: %s (read with offset/limit)]", path);
    free(path);
  } else {
    bf(out, "\n\n[Could not save the full output: %s]", save_err ? save_err : "unknown error");
  }
  free(save_err);
}

/* ------------------------------------------------------------------------- */
/* run_codemode_tool                                                         */

static char *format_error_for_kind(CM *cm, const char *lua_error) {
  if(cm->error_kind == CM_ERR_TIMEOUT) {
    BUF b; bg(&b);
    bf(&b, "Script timed out: Execution timed out after %d ms", cm->timeout_ms);
    return b.p;
  }
  if(cm->error_kind == CM_ERR_INTERRUPT) return xstrdup("Script aborted: Interrupted");
  if(cm->error_kind == CM_ERR_OUTPUT && cm->out_err[0]) return xstrdup(cm->out_err);
  return xstrdup(lua_error && *lua_error ? lua_error : "unknown error");
}

int run_codemode_tool(json_object *args, TOOLRES *res) {
  double started = now_mono();
  memset(res, 0, sizeof *res);
  res->dispatched = 1;
  const char *code_input = GS(args, "code");
  if(!code_input) {
    res->text = xstrdup("codemode: \"code\" is required");
    res->is_error = 1;
    return 1;
  }
  const char *code = 0;
  int max_tokens = DEFAULT_MAX_OUTPUT_TOKENS, timeout_ms = 0;
  char *perr = 0;
  if(parse_source(code_input, &code, &max_tokens, &timeout_ms, &perr) != 0) {
    BUF out; bg(&out);
    double wall = now_mono() - started;
    bf(&out, "Script failed\nWall time %.1f seconds\nOutput:\n", wall);
    bs(&out, "Script error:\n");
    bs(&out, perr ? perr : "invalid source");
    free(perr);
    res->text = out.p ? out.p : xstrdup("Script failed");
    res->is_error = 1;
    return 1;
  }
  CM cm; memset(&cm, 0, sizeof cm);
  cm.mem.limit = CM_MEMORY_LIMIT;
  cm.mem.cm = &cm;
  cm.timeout_ms = timeout_ms;
  cm.deadline = timeout_ms > 0 ? started + (double)timeout_ms / 1000.0 : 0;
  json_object *session_store = G(SSN, "codemode_store");
  if(session_store && json_object_get_type(session_store) == json_type_object) {
    /* Work on a private copy: store() writes are kept only when the script succeeds. */
    const char *sj = json_object_to_json_string_ext(session_store, JSON_PLAIN);
    cm.store = sj ? json_tokener_parse(sj) : 0;
    if(!cm.store || json_object_get_type(cm.store) != json_type_object) {
      if(cm.store) json_object_put(cm.store);
      cm.store = json_object_new_object();
    }
  } else cm.store = json_object_new_object();

  lua_State *L = lua_newstate(cm_alloc, &cm.mem);
  char *lua_error = 0;
  int ok = 0;
  if(!L) {
    lua_error = xstrdup("cannot create Lua state");
  } else {
    build_env(L, &cm); /* leaves env on stack at index 1 */
    int env = 1;
    lua_pushcfunction(L, cm_msghandler); /* index 2 */
      int lstatus = luaL_loadbuffer(L, code, strlen(code), "=codemode");
    if(lstatus != 0) {
      const char *m = lua_tostring(L, -1);
      lua_error = xstrdup(m ? m : "syntax error");
    } else {
      lua_pushvalue(L, env);
      lua_setfenv(L, -2);
      lua_sethook(L, cm_hook, LUA_MASKCOUNT, 1000);
      int status = lua_pcall(L, 0, LUA_MULTRET, 2);
      lua_sethook(L, 0, 0, 0);
      const char *m = status != 0 ? lua_tostring(L, -1) : 0;
      if(cm.exited && cm.error_kind == CM_ERR_NONE) {
        ok = 1;
        /* exit() cancels any trailing result and counts as success */
      } else if(cm.error_kind == CM_ERR_TIMEOUT || cm.error_kind == CM_ERR_INTERRUPT || cm.error_kind == CM_ERR_OUTPUT) {
        ok = 0;
        lua_error = format_error_for_kind(&cm, m ? m : cm.out_err);
      } else if(status != 0) {
        lua_error = format_error_for_kind(&cm, m ? m : "Lua error");
        if(cm.error_kind == CM_ERR_NONE && cm.mem.failed) {
          free(lua_error);
          lua_error = xstrdup("not enough memory");
        }
      } else if(cm.mem.failed) {
        ok = 0;
        lua_error = xstrdup("not enough memory");
      } else {
        ok = 1;
        int top = lua_gettop(L);
        for(int i = 3; i <= top; i++) {
          int t = lua_type(L, i);
          if(t == LUA_TNIL) continue;
          char *js = 0, *err = 0;
          if(t == LUA_TSTRING) {
            size_t n = 0; const char *s = lua_tolstring(L, i, &n);
            js = xstrndup(s, n);
          } else if(lua_json_string_safe(L, i, &js, &err) != 0) {
            ok = 0;
            lua_error = err ? err : xstrdup("cannot serialize return value");
            break;
          }
          if(cm_add_item_raw(&cm, js, strlen(js)) != 0) {
            ok = 0;
            free(lua_error);
            lua_error = xstrdup(cm.out_err);
            free(js);
            break;
          }
          free(js);
        }
      }
      if(cm.mem.failed && cm.error_kind == CM_ERR_NONE && !lua_error) lua_error = xstrdup("not enough memory");
    }
  }

  /* Build output body */
  BUF body; bg(&body);
  int total_text = (int)cm.nitems;
  for(size_t i = 0; i < cm.nitems; i++) {
    if(i > 0 && body.n > 0 && body.p[body.n - 1] != '\n') ba(&body, "\n", 1);
    if(total_text > 1) bf(&body, "==> text %d/%d <==\n", (int)i + 1, total_text);
    ba(&body, cm.items[i].data, cm.items[i].len);
  }
  if(cm.console_calls > 0) {
    if(body.n > 0 && body.p[body.n - 1] != '\n') ba(&body, "\n", 1);
    bs(&body, "<console_output>\n");
    if(cm.console.n) ba(&body, cm.console.p, cm.console.n);
    if(cm.console.n == 0 || cm.console.p[cm.console.n - 1] != '\n') ba(&body, "\n", 1);
    bs(&body, "</console_output>");
  }
  if(!ok) append_error_and_summary(&body, &cm, lua_error, 1);

  BUF truncated; bg(&truncated);
  truncate_combined(body.p ? body.p : "", body.n, max_tokens, &truncated);
  double wall = now_mono() - started;
  BUF result; bg(&result);
  bf(&result, "%s\nWall time %.1f seconds\nOutput:\n", ok ? "Script completed" : "Script failed", wall);
  if(truncated.n) ba(&result, truncated.p, truncated.n);
  bfree(&truncated);
  bfree(&body);
  free(lua_error);

  if(ok) {
    if(cm.store_dirty && SSN) {
      json_object_object_add(SSN, "codemode_store", json_object_get(cm.store));
    }
  }
  if(L) lua_close(L);
  if(cm.store) json_object_put(cm.store);
  for(size_t i = 0; i < cm.nitems; i++) free(cm.items[i].data);
  free(cm.items);
  bfree(&cm.console);
  for(size_t i = 0; i < cm.ncalls; i++) free(cm.calls[i].name);
  free(cm.calls);

  res->text = result.p ? result.p : xstrdup("");
  res->is_error = ok ? 0 : 1;
  return 1;
}
