/*
  Soloua: a tiny coding agent with a LuaJIT codemode.
  Dependencies: json-c, libreadline, libcurl, LuaJIT.
  Public domain.
*/
#ifndef SOLOUA_H
#define SOLOUA_H

#define SOLOUA_VERSION "0.1.1"

#if defined(__GNUC__) || defined(__clang__)
#define PRINTF_FMT(a, b) __attribute__((format(printf, a, b)))
#else
#define PRINTF_FMT(a, b)
#endif

/* Fork children that end with _exit skip the gcov atexit flush. */
#ifdef SOLOUA_COVERAGE
void __gcov_dump(void);
#define COV_DUMP() __gcov_dump()
#else
#define COV_DUMP() ((void)0)
#endif

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <signal.h>
#include <time.h>
#include <json-c/json.h>

/* Owned by main.c */
extern const char *CFG_FILE_ARG; /* -c/--config override, 0 when unset */
extern char *TMP;
extern int TO;
extern int CLR;
extern volatile sig_atomic_t IN;
extern json_object *SSN;
extern char SH[256];

/* Compact JSON helpers. A steals v, as json_object_object_add does. */
#define A(o, k, v) json_object_object_add(o, k, v)
#define S(v) json_object_new_string(v)
#define N(v) json_object_new_int(v)
#define D(v) json_object_new_double(v)
#define B(v) json_object_new_boolean(v)
json_object *G(json_object *o, const char *k);
const char *GS(json_object *o, const char *k);
int GN(json_object *o, const char *k, int d);
double GD(json_object *o, const char *k, double d);
int GB(json_object *o, const char *k, int d);

/* Growable byte buffer, always NUL-terminated once bytes are appended. */
typedef struct { char *p; size_t n, c; } BUF;
void bg(BUF *b);
void ba(BUF *b, const char *s, size_t l);
void bs(BUF *b, const char *s);
void bf(BUF *b, const char *fmt, ...) PRINTF_FMT(2, 3);
void bfree(BUF *b);

double now_mono(void);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
void *xrealloc(void *p, size_t n);
void close_extra_fds(int keep1, int keep2);
int write_all(int fd, const char *p, size_t n);
int is_json_number(json_object *v);
void normalize_name(const char *s, char *out, size_t n);
/* Read fd into b until EOF (status 0), Ctrl-C (1) or deadline (2). */
void read_fd_until(int fd, BUF *b, double deadline, int *status);

/* Filesystem helpers */
int mkdir_p(const char *path);
char *config_dir(void);
char *config_path(const char *sub);
char *find_git_root(const char *cwd);
void strip_trailing_slashes(char *path);
char *read_file_all(const char *path, size_t *len_out, int *err_out);
int write_file_all(const char *path, const char *data, size_t len, int mkparents);
int path_exists(const char *path);
int path_is_dir(const char *path);
char *path_join(const char *a, const char *b);
char *path_dirname(const char *path);
char *path_basename(const char *path);
char *save_temp_file(const char *prefix, const char *ext, const void *data, size_t len, char **err_out);
char *format_size(size_t bytes, char *buf, size_t n);

/* Truncation helpers */
#define DEFAULT_MAX_LINES 2000
#define DEFAULT_MAX_BYTES (50 * 1024)
#define GREP_MAX_LINE_LENGTH 500
#define STRUCTURED_OUTPUT_MAX_BYTES (1024 * 1024)
typedef struct {
  char *content; size_t len;
  int truncated;      /* something was dropped */
  int by_lines;       /* 1 lines, 0 bytes */
  int total_lines, output_lines;
  size_t total_bytes, output_bytes;
  int first_line_exceeds;
  size_t first_line_bytes;
  int last_line_partial;
  int start_line;     /* 1-based line number of first kept line */
} TRUNC;
void truncate_head(const char *s, size_t len, int max_lines, size_t max_bytes, TRUNC *t);
void truncate_tail(const char *s, size_t len, int max_lines, size_t max_bytes, TRUNC *t);
void trunc_free(TRUNC *t);
char *truncate_line(const char *line, size_t max_chars, int *was_truncated);

/* Basic tools */
typedef struct {
  const char *name;
  const char *description;
  const char *guidelines; /* newline separated bullet texts, or NULL */
  const char *params_json;
  const char *output_type; /* compact type for codemode api()/declarations */
} TOOL_DEF;
typedef struct {
  char *text;             /* model-facing text; owned */
  json_object *structured; /* optional structured value; owned */
  json_object *images;    /* optional array of {mime_type,data(base64)}; owned */
  int is_error;
  int dispatched;
} TOOLRES;
void toolres_free(TOOLRES *r);
int tool_def_count(void);

/* One ordered view over built-in, custom and MCP tools. */
enum { TOOL_SRC_BUILTIN = 0, TOOL_SRC_CUSTOM = 1, TOOL_SRC_MCP = 2 };
typedef struct {
  const char *name;
  const char *description;
  const char *guidelines;
  const char *output_type;
  const char *params_json;
  int source;
  int index;
  const TOOL_DEF *def;      /* built-in only */
  json_object *custom;      /* borrowed custom definition, custom only */
} TOOL_ENTRY;
int tool_catalog_count(void);
int tool_catalog_get(int idx, TOOL_ENTRY *e);
int tool_catalog_find(const char *name, TOOL_ENTRY *e);
json_object *tool_build_schema(void); /* new array of OpenAI tool objects */
int tool_execute(const char *name, json_object *args, TOOLRES *res, int nested, double deadline);
void tool_custom_load_layers(void);
int tool_custom_count(void);
int tool_collect_callable(TOOL_DEF **defs_out, char ***owned_params_out);
void tool_free_collected(TOOL_DEF *defs, char **owned_params, int n);
int tool_run_shell(const char *cmd, double timeout_secs, char **out, int *rc,
                   int *timed_out, double *wall, int *was_interrupted);

/* MCP client (mcp.c) */
void mcp_init(void);
void mcp_shutdown(void);
int mcp_tool_count(void);
const char *mcp_tool_name(int idx);
const char *mcp_tool_description(int idx);
const char *mcp_tool_params_json(int idx);
void mcp_call_tool(const char *name, json_object *args, TOOLRES *res);
void mcp_list_info(void);

/* Plugins (plugin.c, ABI in soloua_plugin.h) */
void plugin_init(void);
void plugin_shutdown(void);
int plugin_reload(void);
int plugin_set_enabled(const char *name, int enabled, char **err_out);
void plugin_list_info(void);
int plugin_worker_main(int argc, char **argv);
char *plugin_user_prompt_hook(const char *prompt);
int plugin_pre_tool_hook(const char *tool, json_object *args, int nested,
                         double deadline, char **deny_out);
void plugin_post_tool_hook(const char *tool, json_object *args, int nested,
                           TOOLRES *res, double deadline);
void plugin_turn_end_hook(const char *status, const char *reply, long long duration_ms);

/* Codemode (LuaJIT) */
int run_codemode_tool(json_object *args, TOOLRES *res);
int run_custom_tool(json_object *def, json_object *args, TOOLRES *res, double deadline);
char *codemode_declaration(const TOOL_DEF *d);

/* Session save (main.c) */
void session_save(void);
void session_tools_changed(void);

/* Context compaction and recall (tuck.c) */
void tuck_init(void);
void tuck_reset_cache(void);
int tuck_has_compaction(void);
int tuck_maybe_compact(void);
int tuck_compact(int force);
void tuck_context_info(void);
json_object *tuck_request_messages(void);
int tuck_recall_tool(json_object *args, TOOLRES *res);

/* Runtime config exposed to tuck.c (main.c) */
extern long CFG_CONTEXT_WINDOW;
extern long CFG_RESERVE_TOKENS;
extern double CFG_CUT_AT;

/* Provider helpers exposed to tuck.c (main.c) */
json_object *provider_get(const char *path);
const char *provider_model_id(void);
const char *provider_endpoint(void);
int provider_check(json_object *r, const char *method, const char *path);

#endif
