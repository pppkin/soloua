/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later
*/
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "soloua.h"
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <math.h>
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/types.h>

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
} LUA_MEM;

typedef struct {
  char *data;
  size_t len;
} OUT_ITEM;

typedef struct {
  char *name;
  int ok;
} CALL_REC;

/* Child-side Lua sandbox state. */
enum { CM_ERR_NONE = 0, CM_ERR_LUA, CM_ERR_OUTPUT, CM_ERR_IPC };

typedef struct {
  LUA_MEM mem;
  int fd_in, fd_out;
  int exited;
  int error_kind;
  int allow_store;
  size_t out_chars;
  size_t out_calls;
  json_object *store;
  int store_dirty;
  int call_seq;
  char out_err[160];
  BUF in_buf;
  TOOL_DEF *defs;
  char **owned_params;
  int ndefs;
} CM;

/* Outcome of one forked sandbox run. */
typedef enum {
  SB_PENDING = 0, /* worker not finished yet */
  SB_OK,          /* script completed */
  SB_FAILED,      /* script or sandbox error */
  SB_TIMED_OUT,   /* deadline expired */
  SB_INTERRUPTED  /* cancelled by Ctrl-C / soloua_cancel */
} SB_OUTCOME;

/* Parent-side collected result of one forked sandbox run. */
typedef struct {
  SB_OUTCOME outcome;
  char *error;
  OUT_ITEM *items;
  size_t nitems, cap_items;
  BUF console; int console_calls;
  CALL_REC *calls;
  size_t ncalls, cap_calls;
  json_object *store;
  json_object *images;
  int max_tokens;
  double wall;
} SB_RESULT;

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

static CM *cm_up(lua_State *L) { return (CM *)lua_touserdata(L, lua_upvalueindex(1)); }

static void cm_check_exited(lua_State *L, CM *cm) {
  if(cm && cm->exited) luaL_error(L, "__soloua_exit__");
}

/* ------------------------------------------------------------------------- */
/* IPC line helpers                                                          */

static int ipc_send_json(int fd, json_object *o) {
  const char *s = json_object_to_json_string_ext(o, JSON_PLAIN);
  if(!s) return -1;
  if(write_all(fd, s, strlen(s)) != 0) return -1;
  return write_all(fd, "\n", 1);
}

static int ipc_extract_line(BUF *acc, char **line) {
  if(acc->n == 0) return 0;
  char *nl = memchr(acc->p, '\n', acc->n);
  if(!nl) return 0;
  size_t len = (size_t)(nl - acc->p);
  if(len > 0 && acc->p[len - 1] == '\r') len--;
  *line = xstrndup(acc->p, len);
  size_t consumed = (size_t)(nl - acc->p) + 1;
  size_t rest = acc->n - consumed;
  if(rest) memmove(acc->p, nl + 1, rest);
  acc->n = rest;
  if(acc->p) acc->p[acc->n] = 0;
  return 1;
}

typedef enum {
  IPC_LINE = 0,
  IPC_EOF,
  IPC_TIMEOUT,
  IPC_INTERRUPTED,
  IPC_ERROR
} IPC_STATUS;

/* Returns 0 when a line was read; otherwise -1 with *status set. */
static int ipc_read_line(int fd, BUF *acc, char **line, double deadline,
                         int check_signal, int *status) {
  *line = 0;
  *status = IPC_LINE;
  if(ipc_extract_line(acc, line)) return 0;
  char tmp[65536];
  for(;;) {
    if(check_signal && IN) { *status = IPC_INTERRUPTED; return -1; }
    double wait = 0.1;
    int timed = 0;
    if(deadline > 0) {
      timed = 1;
      double rem = deadline - now_mono();
      if(rem <= 0) { *status = IPC_TIMEOUT; return -1; }
      if(rem < wait) wait = rem;
    }
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv;
    tv.tv_sec = (time_t)wait;
    tv.tv_usec = (suseconds_t)((wait - (double)tv.tv_sec) * 1000000.0);
    if(tv.tv_usec < 0) tv.tv_usec = 0;
    int sr = select(fd + 1, &rfds, 0, 0, (timed || check_signal) ? &tv : 0);
    if(sr < 0) {
      if(errno == EINTR) continue;
      *status = IPC_ERROR;
      return -1;
    }
    if(sr == 0) continue;
    ssize_t n = read(fd, tmp, sizeof tmp);
    if(n < 0) {
      if(errno == EINTR) continue;
      *status = IPC_ERROR;
      return -1;
    }
    if(n == 0) {
      if(ipc_extract_line(acc, line)) return 0;
      *status = IPC_EOF;
      return -1;
    }
    ba(acc, tmp, (size_t)n);
    if(ipc_extract_line(acc, line)) return 0;
  }
}

/* ------------------------------------------------------------------------- */
/* Lua <-> JSON                                                              */

typedef struct {
  lua_State *L;
  const void *stack[64];
  int depth;
  char err[256];
} L2J;

static void l2j_err(L2J *st, const char *fmt, ...) PRINTF_FMT(2, 3);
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

static json_object *lua2json(L2J *st, int idx);

static json_object *lua2json_object(L2J *st, int idx) {
  lua_State *L = st->L;
  int base = lua_gettop(L);
  KV *kvs = 0; size_t nkv = 0, cap = 0;
  lua_pushnil(L);
  while(lua_next(L, idx) != 0) {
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
      goto fail;
    }
    json_object *v = lua2json(st, -1);
    lua_pop(L, 1);
    if(!v) { free(ks); goto fail; }
    if(nkv == cap) { cap = cap ? cap * 2 : 8; kvs = xrealloc(kvs, cap * sizeof *kvs); }
    kvs[nkv].key = ks;
    kvs[nkv].val = v;
    nkv++;
  }
  if(nkv > 1) qsort(kvs, nkv, sizeof *kvs, kv_cmp);
  json_object *obj = json_object_new_object();
  for(size_t i = 0; i < nkv; i++) {
    json_object_object_add(obj, kvs[i].key, kvs[i].val);
    free(kvs[i].key);
  }
  free(kvs);
  return obj;
fail:
  lua_settop(L, base);
  for(size_t i = 0; i < nkv; i++) { free(kvs[i].key); json_object_put(kvs[i].val); }
  free(kvs);
  return NULL;
}

static json_object *lua2json_array(L2J *st, int idx, int len) {
  lua_State *L = st->L;
  json_object *arr = json_object_new_array();
  for(int i = 1; i <= len; i++) {
    lua_rawgeti(L, idx, i);
    json_object *v = lua2json(st, -1);
    lua_pop(L, 1);
    if(!v) { json_object_put(arr); return NULL; }
    json_object_array_add(arr, v);
  }
  return arr;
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
      json_object *out = 0;
      if(array_ok && count == len) out = lua2json_array(st, idx, len);
      else out = lua2json_object(st, idx);
      lua_settop(L, base);
      st->depth--;
      return out;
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

static char *lua_value_to_json_string(lua_State *L, int idx) {
  char *out = 0, *err = 0;
  if(lua_json_string_safe(L, idx, &out, &err) != 0) {
    lua_pushstring(L, err ? err : "cannot serialize value");
    free(err);
    lua_error(L);
    return 0;
  }
  return out;
}

/* ------------------------------------------------------------------------- */
/* Child output helpers (stream events to the parent)                        */

static int cm_send_event(CM *cm, const char *type, const char *s, size_t n) {
  json_object *ev = json_object_new_object();
  A(ev, "t", S(type));
  A(ev, "s", json_object_new_string_len(s, (int)n));
  int rc = ipc_send_json(cm->fd_out, ev);
  json_object_put(ev);
  return rc;
}

static int cm_emit(CM *cm, const char *type, const char *s, size_t n) {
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
  if(cm_send_event(cm, type, s, n) != 0) {
    cm->error_kind = CM_ERR_IPC;
    snprintf(cm->out_err, sizeof cm->out_err, "codemode host disconnected");
    return -1;
  }
  cm->out_chars += n;
  cm->out_calls++;
  return 0;
}
static int cm_add_item_raw(CM *cm, const char *s, size_t n) {
  return cm_emit(cm, "text", s, n);
}
static void cm_add_item(lua_State *L, CM *cm, const char *s, size_t n) {
  if(cm_emit(cm, "text", s, n) != 0) luaL_error(L, "%s", cm->out_err);
}

static void cm_add_console(lua_State *L, CM *cm, const char *s, size_t n) {
  if(cm_emit(cm, "console", s, n) != 0) luaL_error(L, "%s", cm->out_err);
}

/* ------------------------------------------------------------------------- */
/* Script globals                                                            */

static int l_text(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check_exited(L, cm);
  if(lua_gettop(L) < 1 || lua_isnil(L, 1)) return 0;
  if(lua_type(L, 1) == LUA_TSTRING) {
    size_t n = 0; const char *s = lua_tolstring(L, 1, &n);
    cm_add_item(L, cm, s, n);
  } else {
    char *js = lua_value_to_json_string(L, 1);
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
  cm_check_exited(L, cm);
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
  cm_check_exited(L, cm);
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
  cm_check_exited(L, cm);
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

static const TOOL_DEF *callable_find_loose(CM *cm, const char *name) {
  if(!name || !cm) return NULL;
  if(!strncmp(name, "tools.", 6)) name += 6;
  for(int i = 0; i < cm->ndefs; i++) {
    if(!strcmp(cm->defs[i].name, name)) return &cm->defs[i];
  }
  char want[128]; normalize_name(name, want, sizeof want);
  if(!*want) return NULL;
  const TOOL_DEF *found = NULL;
  int count = 0;
  for(int i = 0; i < cm->ndefs; i++) {
    char c[128]; normalize_name(cm->defs[i].name, c, sizeof c);
    if(!strcmp(c, want)) { found = &cm->defs[i]; count++; }
  }
  return count == 1 ? found : NULL;
}

typedef struct { const TOOL_DEF *d; double score; int idx; } HIT;
static int hit_cmp(const void *a, const void *b) {
  const HIT *x = a, *y = b;
  if(x->score > y->score) return -1;
  if(x->score < y->score) return 1;
  return x->idx - y->idx;
}

static int search_hits(CM *cm, const char *query, int limit, const TOOL_DEF **hits, int max_hits) {
  char q[512];
  snprintf(q, sizeof q, "%s", query ? query : "");
  for(char *p = q; *p; p++) *p = (char)tolower((unsigned char)*p);
  char *tokens[32]; int ntok = 0;
  char *save = 0;
  for(char *t = strtok_r(q, " \t\r\n,.;:/\\|_-", &save); t && ntok < 32; t = strtok_r(NULL, " \t\r\n,.;:/\\|_-", &save))
    tokens[ntok++] = t;
  HIT list[64]; int n = 0;
  for(int i = 0; i < cm->ndefs && n < 64; i++) {
    const TOOL_DEF *d = &cm->defs[i];
    char name[128], desc[4096], params[4096], guide[2048];
    snprintf(name, sizeof name, "%s", d->name ? d->name : "");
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
  if(n > 1) qsort(list, (size_t)n, sizeof *list, hit_cmp);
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
  cm_check_exited(L, cm);
  int nargs = lua_gettop(L);
  if(nargs == 0) return luaL_error(L, "api() expects a tool name, namespace, or { query = \"...\" }");
  BUF out; bg(&out);
  for(int i = 1; i <= nargs; i++) {
    if(out.n > 0) ba(&out, "\n\n", 2);
    int t = lua_type(L, i);
    if(t == LUA_TSTRING) {
      const char *s = lua_tostring(L, i);
      const TOOL_DEF *d = callable_find_loose(cm, s);
      if(d) {
        char *decl = codemode_declaration(d);
        bs(&out, decl);
        free(decl);
      } else {
        const TOOL_DEF *hits[16];
        int n = search_hits(cm, s, 6, hits, 16);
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
        int n = search_hits(cm, q, limit, hits, 32);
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
      lua_settop(L, nargs);
    } else {
      bfree(&out);
      luaL_error(L, "api() arguments must be strings or { query = \"...\" } tables");
    }
  }
  lua_pushlstring(L, out.p ? out.p : "", out.n);
  bfree(&out);
  return 1;
}

static int l_searchTools(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check_exited(L, cm);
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
  int n = search_hits(cm, query, limit, hits, 64);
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
  cm_check_exited(L, cm);
  if(lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TSTRING)
    return luaL_error(L, "describeTool() expects a tool name");
  const TOOL_DEF *d = callable_find_loose(cm, lua_tostring(L, 1));
  if(!d) { lua_pushnil(L); return 1; }
  char *decl = codemode_declaration(d);
  lua_pushstring(L, decl);
  free(decl);
  return 1;
}

static int l_describeNamespace(lua_State *L) {
  CM *cm = cm_up(L);
  cm_check_exited(L, cm);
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
  cm_check_exited(L, cm);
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
  int id = ++cm->call_seq;
  json_object *req = json_object_new_object();
  A(req, "t", S("call"));
  A(req, "id", N(id));
  A(req, "name", S(name));
  A(req, "args", args);
  if(ipc_send_json(cm->fd_out, req) != 0) {
    json_object_put(req);
    return luaL_error(L, "codemode host disconnected");
  }
  json_object_put(req);
  char *line = 0;
  int rd_status = 0;
  if(ipc_read_line(cm->fd_in, &cm->in_buf, &line, 0, 0, &rd_status) != 0) {
    return luaL_error(L, "codemode host disconnected");
  }
  json_object *resp = json_tokener_parse(line);
  free(line);
  if(!resp || json_object_get_type(resp) != json_type_object) {
    if(resp) json_object_put(resp);
    return luaL_error(L, "codemode host sent an invalid tool response");
  }
  int ok = GB(resp, "ok", 0);
  if(ok) {
    json_object *v = G(resp, "value");
    json_to_lua(L, v, 0);
    json_object_put(resp);
    return 1;
  }
  const char *err = GS(resp, "error");
  lua_pushstring(L, err && *err ? err : "tool failed");
  json_object_put(resp);
  return lua_error(L);
}

static int l_tools_index(lua_State *L) {
  CM *cm = cm_up(L);
  if(lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
  const char *key = lua_tostring(L, 2);
  const TOOL_DEF *d = callable_find_loose(cm, key);
  if(d) {
    lua_getfield(L, 1, d->name);
    return 1;
  }
  if(!strcmp(key, "codemode") || !strcmp(key, "Codemode"))
    return luaL_error(L, "tools.codemode is not available: scripts cannot start other codemode scripts");
  BUF b; bg(&b);
  bf(&b, "Unknown tool \"%s\". Available tools: ", key);
  for(int i = 0; i < cm->ndefs; i++) {
    if(i > 0) bs(&b, ", ");
    bs(&b, cm->defs[i].name ? cm->defs[i].name : "");
  }
  lua_pushlstring(L, b.p ? b.p : "", b.n);
  bfree(&b);
  return lua_error(L);
}

/* ------------------------------------------------------------------------- */
/* Source options parsing                                                    */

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

static int check_options_late(const char *nl, char **err_out) {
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
  return 0;
}

static int parse_options_directive(const char *dir, size_t dlen, int *max_tokens_out,
                                   int *timeout_ms_out, char **err_out) {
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
  return 0;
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
  if(check_options_late(nl, err_out) != 0) return -1;
  const char *dir = options_directive(input, first_len);
  if(!dir) return 0;
  if(!nl) {
    *err_out = xstrdup("The @options line must be followed by Lua source on subsequent lines");
    return -1;
  }
  const char *rest = nl;
  const char *code = nl + 1;
  const char *q = code;
  while(*q && isspace((unsigned char)*q)) q++;
  if(!*q) {
    *err_out = xstrdup("The @options line must be followed by Lua source on subsequent lines");
    return -1;
  }
  size_t dlen = first_len - (size_t)(dir - input);
  if(parse_options_directive(dir, dlen, max_tokens_out, timeout_ms_out, err_out) != 0) return -1;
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

static void build_env(lua_State *L, CM *cm, json_object *args) {
  luaL_openlibs(L);
  /* JIT stays enabled: timeout/Ctrl-C are enforced by the parent killing this process. */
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
  if(cm->allow_store) {
    set_cfunc(L, env, cm, "store", l_store);
    set_cfunc(L, env, cm, "load", l_load_store);
  }
  set_cfunc(L, env, cm, "api", l_api);
  set_cfunc(L, env, cm, "searchTools", l_searchTools);
  set_cfunc(L, env, cm, "describeTool", l_describeTool);
  set_cfunc(L, env, cm, "describeNamespace", l_describeNamespace);

  lua_newtable(L);
  static const char *levels[] = { "log", "info", "warn", "error", "debug", NULL };
  for(int i = 0; levels[i]; i++) {
    lua_pushlightuserdata(L, cm);
    lua_pushcclosure(L, l_console, 1);
    lua_setfield(L, -2, levels[i]);
  }
  lua_setfield(L, env, "console");

  lua_newtable(L);
  for(int i = 0; i < cm->ndefs; i++) {
    const TOOL_DEF *d = &cm->defs[i];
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

  lua_newtable(L);
  int idx = 1;
  for(int i = 0; i < cm->ndefs; i++) {
    const TOOL_DEF *d = &cm->defs[i];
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

  if(args) {
    json_to_lua(L, args, 0);
    lua_setfield(L, env, "args");
  }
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
/* Child sandbox                                                             */

static void child_init_cm(CM *cm, int allow_store, int fd_in, int fd_out) {
  memset(cm, 0, sizeof *cm);
  cm->fd_in = fd_in;
  cm->fd_out = fd_out;
  cm->allow_store = allow_store;
  cm->mem.limit = CM_MEMORY_LIMIT;
  if(allow_store) {
    json_object *ss = SSN ? G(SSN, "codemode_store") : 0;
    if(ss && json_object_get_type(ss) == json_type_object) {
      const char *sj = json_object_to_json_string_ext(ss, JSON_PLAIN);
      cm->store = sj ? json_tokener_parse(sj) : 0;
      if(!cm->store || json_object_get_type(cm->store) != json_type_object) {
        if(cm->store) json_object_put(cm->store);
        cm->store = json_object_new_object();
      }
    } else cm->store = json_object_new_object();
  }
  cm->ndefs = tool_collect_callable(&cm->defs, &cm->owned_params);
}

static int child_collect_returns(lua_State *L, CM *cm, char **err_out) {
  int top = lua_gettop(L);
  for(int i = 3; i <= top; i++) {
    int t = lua_type(L, i);
    if(t == LUA_TNIL) continue;
    char *js = 0, *err = 0;
    if(t == LUA_TSTRING) {
      size_t n = 0; const char *s = lua_tolstring(L, i, &n);
      js = xstrndup(s, n);
    } else if(lua_json_string_safe(L, i, &js, &err) != 0) {
      *err_out = err ? err : xstrdup("cannot serialize return value");
      return -1;
    }
    if(cm_add_item_raw(cm, js, strlen(js)) != 0) {
      free(js);
      *err_out = xstrdup(cm->out_err[0] ? cm->out_err : "output error");
      return -1;
    }
    free(js);
  }
  if(cm->error_kind != CM_ERR_NONE) {
    *err_out = xstrdup(cm->out_err[0] ? cm->out_err : "sandbox error");
    return -1;
  }
  return 0;
}

static char *child_eval(CM *cm, lua_State *L, json_object *args, const char *code,
                        const char *chunkname, int *ok_out) {
  *ok_out = 0;
  build_env(L, cm, args);
  int env = 1;
  lua_pushcfunction(L, cm_msghandler);
  int lstatus = luaL_loadbuffer(L, code, strlen(code), chunkname);
  if(lstatus != 0) {
    const char *m = lua_tostring(L, -1);
    BUF eb; bg(&eb);
    bs(&eb, m && *m ? m : "syntax error");
    bs(&eb, "\nHint: scripts are Lua 5.1 (LuaJIT), not Python or Lua 5.2+; use bit.* for bitwise ops, unpack not table.unpack, .. for concat, ~= for inequality, and 1-based tables.");
    return eb.p ? eb.p : xstrdup("syntax error");
  }
  lua_pushvalue(L, env);
  lua_setfenv(L, -2);
  int status = lua_pcall(L, 0, LUA_MULTRET, 2);
  const char *m = status != 0 ? lua_tostring(L, -1) : 0;
  char *error = 0;
  if(cm->exited && cm->error_kind == CM_ERR_NONE) {
    *ok_out = 1;
  } else if(cm->error_kind != CM_ERR_NONE) {
    error = xstrdup(cm->out_err[0] ? cm->out_err : "sandbox error");
  } else if(status != 0) {
    if(cm->mem.failed) error = xstrdup("not enough memory");
    else error = xstrdup(m && *m ? m : "Lua error");
  } else if(cm->mem.failed) {
    error = xstrdup("not enough memory");
  } else {
    *ok_out = 1;
    if(child_collect_returns(L, cm, &error) != 0) *ok_out = 0;
  }
  return error;
}

static void child_send_done(int fd_out, int ok, const char *error, CM *cm, int allow_store) {
  json_object *done = json_object_new_object();
  A(done, "t", S("done"));
  A(done, "ok", B(ok));
  if(ok) {
    if(allow_store && cm->store_dirty && cm->store)
      A(done, "store", json_object_get(cm->store));
  } else {
    A(done, "error", S(error ? error : "unknown error"));
  }
  ipc_send_json(fd_out, done);
  json_object_put(done);
}

static void sandbox_child(const char *code, json_object *args, const char *chunkname,
                          int allow_store, int fd_in, int fd_out) {
  CM cm;
  child_init_cm(&cm, allow_store, fd_in, fd_out);
  char *error = 0;
  int ok = 0;
  lua_State *L = lua_newstate(cm_alloc, &cm.mem);
  if(!L) error = xstrdup("cannot create Lua state");
  else error = child_eval(&cm, L, args, code, chunkname, &ok);
  child_send_done(fd_out, ok, error, &cm, allow_store);
  free(error);
  if(L) lua_close(L);
  tool_free_collected(cm.defs, cm.owned_params, cm.ndefs);
  if(cm.store) json_object_put(cm.store);
  bfree(&cm.in_buf);
}

/* ------------------------------------------------------------------------- */
/* Parent-side collection and formatting                                     */

static void pc_add_item(SB_RESULT *sb, const char *s, size_t n) {
  if(sb->nitems == sb->cap_items) {
    sb->cap_items = sb->cap_items ? sb->cap_items * 2 : 8;
    sb->items = xrealloc(sb->items, sb->cap_items * sizeof *sb->items);
  }
  sb->items[sb->nitems].data = xstrndup(s, n);
  sb->items[sb->nitems].len = n;
  sb->nitems++;
}

static void pc_add_console(SB_RESULT *sb, const char *s, size_t n) {
  ba(&sb->console, s, n);
  ba(&sb->console, "\n", 1);
  sb->console_calls++;
}

static void pc_record_call(SB_RESULT *sb, const char *name, int ok) {
  if(sb->ncalls == sb->cap_calls) {
    sb->cap_calls = sb->cap_calls ? sb->cap_calls * 2 : 8;
    sb->calls = xrealloc(sb->calls, sb->cap_calls * sizeof *sb->calls);
  }
  sb->calls[sb->ncalls].name = xstrdup(name ? name : "");
  sb->calls[sb->ncalls].ok = ok;
  sb->ncalls++;
}

static void sb_free(SB_RESULT *sb) {
  if(!sb) return;
  free(sb->error);
  for(size_t i = 0; i < sb->nitems; i++) free(sb->items[i].data);
  free(sb->items);
  bfree(&sb->console);
  for(size_t i = 0; i < sb->ncalls; i++) free(sb->calls[i].name);
  free(sb->calls);
  if(sb->store) json_object_put(sb->store);
  if(sb->images) json_object_put(sb->images);
  memset(sb, 0, sizeof *sb);
}

static void build_body(const SB_RESULT *sb, int numbered, BUF *body) {
  int total_text = (int)sb->nitems;
  for(size_t i = 0; i < sb->nitems; i++) {
    if(i > 0 && body->n > 0 && body->p[body->n - 1] != '\n') ba(body, "\n", 1);
    if(numbered && total_text > 1) bf(body, "==> text %d/%d <==\n", (int)i + 1, total_text);
    ba(body, sb->items[i].data, sb->items[i].len);
  }
  if(sb->console_calls > 0) {
    if(body->n > 0 && body->p[body->n - 1] != '\n') ba(body, "\n", 1);
    bs(body, "<console_output>\n");
    if(sb->console.n) ba(body, sb->console.p, sb->console.n);
    if(sb->console.n == 0 || sb->console.p[sb->console.n - 1] != '\n') ba(body, "\n", 1);
    bs(body, "</console_output>");
  }
}

static void append_error_and_summary(BUF *out, const SB_RESULT *sb, const char *error, int include_summary) {
  if(out->n > 0 && out->p[out->n - 1] != '\n') ba(out, "\n", 1);
  bs(out, "Script error:\n");
  bs(out, error && *error ? error : "unknown error");
  if(include_summary) {
    ba(out, "\n\n", 2);
    if(sb->ncalls == 0) bs(out, "No tool calls were made.");
    else {
      bs(out, "Tool calls made before the failure (they are not undone): ");
      for(size_t i = 0; i < sb->ncalls; i++) {
        if(i > 0) bs(out, ", ");
        bf(out, "%s (%s)", sb->calls[i].name, sb->calls[i].ok ? "ok" : "error");
      }
    }
  }
}

static char *sb_error_text(const SB_RESULT *sb) {
  if(sb->outcome == SB_TIMED_OUT) {
    BUF b; bg(&b);
    bf(&b, "Script timed out: %s", sb->error && *sb->error ? sb->error : "Execution timed out");
    return b.p ? b.p : xstrdup("Script timed out");
  }
  if(sb->outcome == SB_INTERRUPTED) return xstrdup("Script aborted: Interrupted");
  return xstrdup(sb->error && *sb->error ? sb->error : "unknown error");
}

static void build_sandbox_body(SB_RESULT *sb, int numbered, int no_output_placeholder, BUF *body) {
  build_body(sb, numbered, body);
  if(sb->outcome != SB_OK) {
    char *et = sb_error_text(sb);
    append_error_and_summary(body, sb, et, 1);
    free(et);
  } else if(no_output_placeholder && body->n == 0) {
    bs(body, "(no output)");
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

static void set_timeout_error(SB_RESULT *sb, int timeout_ms) {
  sb->outcome = SB_TIMED_OUT;
  free(sb->error);
  BUF b; bg(&b);
  if(timeout_ms > 0) bf(&b, "Execution timed out after %d ms", timeout_ms);
  else bs(&b, "Execution timed out");
  sb->error = b.p ? b.p : xstrdup("Execution timed out");
}

/* ------------------------------------------------------------------------- */
/* Forked sandbox runner                                                     */

static int sandbox_prepare(const char *code_input, double caller_deadline, double started,
                           const char **code_out, SB_RESULT *sb, int *timeout_ms_out,
                           double *deadline_out) {
  const char *code = 0;
  int max_tokens = DEFAULT_MAX_OUTPUT_TOKENS, timeout_ms = 0;
  char *perr = 0;
  if(parse_source(code_input, &code, &max_tokens, &timeout_ms, &perr) != 0) {
    sb->outcome = SB_FAILED;
    sb->error = perr ? perr : xstrdup("invalid source");
    sb->max_tokens = max_tokens;
    sb->wall = now_mono() - started;
    return -1;
  }
  sb->max_tokens = max_tokens;
  double deadline = timeout_ms > 0 ? started + (double)timeout_ms / 1000.0 : 0;
  if(caller_deadline > 0 && (deadline == 0 || caller_deadline < deadline)) deadline = caller_deadline;
  if(deadline > 0 && now_mono() >= deadline) {
    set_timeout_error(sb, timeout_ms);
    sb->wall = now_mono() - started;
    return -1;
  }
  *code_out = code;
  *timeout_ms_out = timeout_ms;
  *deadline_out = deadline;
  return 0;
}

/* Handles one "call" message from the sandbox. Consumes msg; returns 1 to stop the loop. */
static int sandbox_handle_call(SB_RESULT *sb, json_object *msg, double deadline, int fd) {
  const char *name = GS(msg, "name");
  if(!name) name = "";
  json_object *a = G(msg, "args");
  if(!a || json_object_get_type(a) != json_type_object) {
    if(a) json_object_get(a);
    else a = json_object_new_object();
  } else json_object_get(a);
  int id = GN(msg, "id", 0);
  if(IN) {
    sb->outcome = SB_INTERRUPTED;
    json_object_put(a);
    json_object_put(msg);
    return 1;
  }
  if(deadline > 0 && now_mono() >= deadline) {
    sb->outcome = SB_TIMED_OUT;
    json_object_put(a);
    json_object_put(msg);
    return 1;
  }
  TOOLRES res;
  memset(&res, 0, sizeof res);
  tool_execute(name, a, &res, 1, deadline);
  pc_record_call(sb, name, res.is_error ? 0 : 1);
  if(res.images && json_object_get_type(res.images) == json_type_array) {
    size_t nimg = json_object_array_length(res.images);
    if(nimg) {
      if(!sb->images) sb->images = json_object_new_array();
      for(size_t ii = 0; ii < nimg; ii++)
        json_object_array_add(sb->images, json_object_get(json_object_array_get_idx(res.images, (int)ii)));
    }
  }
  if(deadline > 0 && now_mono() >= deadline) {
    sb->outcome = SB_TIMED_OUT;
    toolres_free(&res);
    json_object_put(a);
    json_object_put(msg);
    return 1;
  }
  json_object *resp = json_object_new_object();
  A(resp, "t", S("result"));
  A(resp, "id", N(id));
  if(res.structured) {
    A(resp, "ok", B(1));
    A(resp, "value", json_object_get(res.structured));
  } else if(res.is_error) {
    A(resp, "ok", B(0));
    A(resp, "error", S(res.text ? res.text : "tool failed"));
  } else {
    A(resp, "ok", B(1));
    A(resp, "value", S(res.text ? res.text : ""));
  }
  ipc_send_json(fd, resp);
  json_object_put(resp);
  toolres_free(&res);
  json_object_put(a);
  json_object_put(msg);
  return 0;
}

/* Parent-side IPC loop: streams output back, executes tool calls, then reaps the worker. */
static void sandbox_session(SB_RESULT *sb, pid_t pid, int to_child, int from_child,
                            double deadline, int timeout_ms, int allow_store, double started) {
  BUF inbuf; bg(&inbuf);
  int done_received = 0;
  for(;;) {
    char *line = 0;
    int rstatus = 0;
    if(ipc_read_line(from_child, &inbuf, &line, deadline, 1, &rstatus) != 0) {
      if(rstatus == IPC_TIMEOUT) sb->outcome = SB_TIMED_OUT;
      else if(rstatus == IPC_INTERRUPTED) sb->outcome = SB_INTERRUPTED;
      else if(rstatus == IPC_EOF) {
        sb->outcome = SB_FAILED;
        if(!sb->error) sb->error = xstrdup("sandbox worker exited before returning a result");
      } else {
        sb->outcome = SB_FAILED;
        if(!sb->error) sb->error = xstrdup("sandbox IPC error");
      }
      break;
    }
    json_object *msg = json_tokener_parse(line);
    free(line);
    if(!msg || json_object_get_type(msg) != json_type_object) {
      if(msg) json_object_put(msg);
      continue;
    }
    const char *t = GS(msg, "t");
    if(!t) {
      json_object_put(msg);
      continue;
    }
    if(!strcmp(t, "text")) {
      json_object *sv = G(msg, "s");
      if(sv && json_object_get_type(sv) == json_type_string)
        pc_add_item(sb, json_object_get_string(sv), (size_t)json_object_get_string_len(sv));
    } else if(!strcmp(t, "console")) {
      json_object *sv = G(msg, "s");
      if(sv && json_object_get_type(sv) == json_type_string)
        pc_add_console(sb, json_object_get_string(sv), (size_t)json_object_get_string_len(sv));
    } else if(!strcmp(t, "call")) {
      if(sandbox_handle_call(sb, msg, deadline, to_child)) break;
      continue;
    } else if(!strcmp(t, "done")) {
      if(GB(msg, "ok", 0)) {
        sb->outcome = SB_OK;
        json_object *st = G(msg, "store");
        if(st && json_object_get_type(st) == json_type_object) sb->store = json_object_get(st);
      } else {
        sb->outcome = SB_FAILED;
        const char *e = GS(msg, "error");
        sb->error = xstrdup(e && *e ? e : "unknown error");
      }
      done_received = 1;
      json_object_put(msg);
      break;
    }
    json_object_put(msg);
  }
  bfree(&inbuf);
  if(!done_received) kill(pid, SIGKILL);
  int ws = 0;
  waitpid(pid, &ws, 0);
  close(to_child);
  close(from_child);
  sb->wall = now_mono() - started;
  if(sb->outcome == SB_TIMED_OUT) {
    set_timeout_error(sb, timeout_ms);
  } else if(sb->outcome == SB_INTERRUPTED) {
    free(sb->error);
    sb->error = xstrdup("Interrupted");
  } else if(!done_received) {
    sb->outcome = SB_FAILED;
    if(!sb->error) sb->error = xstrdup("sandbox worker exited before returning a result");
  }
  if(sb->outcome == SB_OK && allow_store && sb->store && SSN) {
    A(SSN, "codemode_store", json_object_get(sb->store));
  }
}

static int run_sandbox(const char *code_input, json_object *args, const char *chunkname,
                       int allow_store, double caller_deadline, SB_RESULT *sb) {
  memset(sb, 0, sizeof *sb);
  double started = now_mono();
  const char *code = 0;
  int timeout_ms = 0;
  double deadline = 0;
  if(sandbox_prepare(code_input, caller_deadline, started, &code, sb, &timeout_ms, &deadline) != 0)
    return 0;
  int p2c[2], c2p[2];
  if(pipe(p2c) != 0) {
    sb->error = xstrdup("cannot create pipe");
    return 0;
  }
  if(pipe(c2p) != 0) {
    close(p2c[0]); close(p2c[1]);
    sb->error = xstrdup("cannot create pipe");
    return 0;
  }
  pid_t pid = fork();
  if(pid < 0) {
    close(p2c[0]); close(p2c[1]); close(c2p[0]); close(c2p[1]);
    sb->error = xstrdup("cannot fork sandbox worker");
    return 0;
  }
  if(pid == 0) {
    close_extra_fds(p2c[0], c2p[1]);
    setpgid(0, 0);
    signal(SIGINT, SIG_IGN);
    sandbox_child(code, args, chunkname, allow_store, p2c[0], c2p[1]);
    close(p2c[0]);
    close(c2p[1]);
    COV_DUMP();
    _exit(0);
  }
  close(p2c[0]);
  close(c2p[1]);
  (void)setpgid(pid, pid);
  sandbox_session(sb, pid, p2c[1], c2p[0], deadline, timeout_ms, allow_store, started);
  return sb->outcome == SB_OK ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* Public entry points                                                       */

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
  SB_RESULT sb;
  run_sandbox(code_input, NULL, "=codemode", 1, 0, &sb);
  BUF body; bg(&body);
  build_sandbox_body(&sb, 1, 0, &body);
  BUF truncated; bg(&truncated);
  truncate_combined(body.p ? body.p : "", body.n, sb.max_tokens, &truncated);
  double wall = now_mono() - started;
  BUF result; bg(&result);
  bf(&result, "%s\nWall time %.1f seconds\nOutput:\n", sb.outcome == SB_OK ? "Script completed" : "Script failed", wall);
  if(truncated.n) ba(&result, truncated.p, truncated.n);
  res->text = result.p ? result.p : xstrdup("");
  res->is_error = sb.outcome == SB_OK ? 0 : 1;
  if(sb.images) { res->images = sb.images; sb.images = 0; }
  bfree(&truncated);
  bfree(&body);
  sb_free(&sb);
  return 1;
}

static int custom_depth = 0;

int run_custom_tool(json_object *def, json_object *args, TOOLRES *res, double deadline) {
  res->dispatched = 1;
  if(custom_depth >= 8) {
    res->text = xstrdup("Custom tool recursion limit reached (max depth 8)");
    res->is_error = 1;
    return 1;
  }
  const char *name = def ? GS(def, "name") : 0;
  const char *code = def ? GS(def, "code") : 0;
  if(!name || !*name || !code) {
    res->text = xstrdup("Custom tool definition is invalid");
    res->is_error = 1;
    return 1;
  }
  BUF cn; bg(&cn);
  bf(&cn, "=tool:%s", name);
  SB_RESULT sb;
  custom_depth++;
  run_sandbox(code, args, cn.p ? cn.p : "=tool", 0, deadline, &sb);
  custom_depth--;
  bfree(&cn);
  BUF body; bg(&body);
  build_sandbox_body(&sb, 0, 1, &body);
  BUF truncated; bg(&truncated);
  truncate_combined(body.p ? body.p : "", body.n, sb.max_tokens, &truncated);
  res->text = truncated.p ? truncated.p : xstrdup("");
  truncated.p = 0;
  res->is_error = sb.outcome == SB_OK ? 0 : 1;
  if(sb.images) { res->images = sb.images; sb.images = 0; }
  bfree(&truncated);
  bfree(&body);
  sb_free(&sb);
  return 1;
}
