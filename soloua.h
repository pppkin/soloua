/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua: internal shared declarations between engine and modules.
  Front ends include libsoloua.h only; never this header.
*/
#ifndef SOLOUA_H
#define SOLOUA_H

#include "libsoloua.h"
#include "util.h"

typedef struct { char *name, *desc, *body; } UCMD;
typedef struct { char *name, *desc, *path; } SKILL;

/* Background subagent job owned by this process (subagent.c). */
typedef struct {
  char *sid;      /* job id == pinned session id */
  pid_t pid;
  int wake_fd;    /* read end of the exit pipe: closes when the child exits */
  double started;
  int exited;     /* reaped; no result file appeared */
} SA_JOB;

/* Engine context: one active instance per process is used by the modules
   (tools, codemode, tuck, mcp, plugin) through SOLOUA_CUR. */
struct soloua_ctx {
  /* configuration and paths */
  char *ep, *key, *mod, *rsn, *sys, *sf, *sdir, *tmp, *ua, *sess_hdr;
  char sh[256];
  int to;
  double temp;
  int stream, verbose, no_color, reasoning_color, tool_color;
  unsigned char cfg_src[24]; /* one byte per CFG_KEY (engine.h) */
  char *cfg_file;
  int cfg_file_loaded;
  char *cfg_file_arg;
  long cfg_context_window, cfg_reserve_tokens;
  double cfg_cut_at;
  char *workspace;
  /* runtime */
  int session_pinned; /* soloua_attach(): save only to .soloua_sessions/<id>.json */
  volatile sig_atomic_t in;
  const char *tool_id; /* tool call id of the running tool, for nested event tags */
  int subagent_depth;  /* >0 inside a subagent run: no nested subagent tool */
  char **tool_allow;   /* optional tool name allowlist (subagent `tools` arg) */
  int ntool_allow;
  SA_JOB *jobs;        /* background subagent jobs started by this process */
  int njobs, cjobs;
  json_object *ssn;
  char **models;
  int nmodels;
  /* registries */
  UCMD *ucmds;
  int nucmd, cucmd;
  SKILL *skills;
  int nskill, cskill;
  /* event sink */
  void *ud;
  soloua_event_fn on_event;
};

extern soloua_ctx *SOLOUA_CUR;

/* Module access to the active context. Read-only; the engine owns writes. */
#define SSN (SOLOUA_CUR ? SOLOUA_CUR->ssn : 0)
#define IN (SOLOUA_CUR ? (int)SOLOUA_CUR->in : 0)
#define TMP (SOLOUA_CUR ? SOLOUA_CUR->tmp : 0)
#define TO (SOLOUA_CUR ? SOLOUA_CUR->to : 0)
#define SH (SOLOUA_CUR->sh)
#define CFG_CONTEXT_WINDOW (SOLOUA_CUR->cfg_context_window)
#define CFG_RESERVE_TOKENS (SOLOUA_CUR->cfg_reserve_tokens)
#define CFG_CUT_AT (SOLOUA_CUR->cfg_cut_at)

/* Engine events used by modules (engine.c) */
void eng_emit(json_object *ev);
void eng_event_compacted(long before, long after, size_t boundary);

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
/* Honours the active context's tool scope (subagent depth and allowlist). */
int tool_allowed(const char *name);
json_object *tool_build_schema(void); /* new array of OpenAI tool objects */
int tool_execute(const char *name, json_object *args, TOOLRES *res, int nested, double deadline);
void tool_custom_load_layers(void);
void tool_custom_unload(void);
int tool_custom_count(void);
int tool_collect_callable(TOOL_DEF **defs_out, char ***owned_params_out);
void tool_free_collected(TOOL_DEF *defs, char **owned_params, int n);
typedef enum {
  SHELL_OK = 0,      /* ran to completion (rc holds the exit status) */
  SHELL_TIMED_OUT,   /* deadline expired and the process group was killed */
  SHELL_INTERRUPTED, /* Ctrl-C / cancel interrupted the command */
  SHELL_TOO_LARGE    /* output hit the size cap and the process group was killed */
} SHELL_OUTCOME;
int tool_run_shell(const char *cmd, double timeout_secs, char **out, int *rc,
                   SHELL_OUTCOME *outcome, double *wall);

/* MCP client (mcp.c) */
void mcp_init(void);
void mcp_detach(void);
void mcp_shutdown(void);
int mcp_tool_count(void);
const char *mcp_tool_name(int idx);
const char *mcp_tool_description(int idx);
const char *mcp_tool_params_json(int idx);
void mcp_call_tool(const char *name, json_object *args, TOOLRES *res);
json_object *mcp_list_info(void);

/* Plugins (plugin.c, ABI in soloua_plugin.h) */
void plugin_init(void);
void plugin_shutdown(void);
int plugin_reload(void);
int plugin_set_enabled(const char *name, int enabled, char **err_out);
json_object *plugin_list_info(void);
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

/* Subagent (subagent.c): one forked engine turn on a pinned session. */
int run_subagent_tool(json_object *args, TOOLRES *res, double deadline);
void subagent_cleanup(void);

/* Session save (session.c) */
void session_save(void);
void session_tools_changed(void);

/* Context compaction and recall (tuck.c) */
void tuck_init(void);
void tuck_reset_cache(void);
int tuck_has_compaction(void);
int tuck_maybe_compact(void);
int tuck_compact(int force);
json_object *tuck_context_info(void);
json_object *tuck_request_messages(void);
int tuck_recall_tool(json_object *args, TOOLRES *res);

/* Provider helpers exposed to tuck.c (provider.c) */
json_object *provider_get(const char *path);
const char *provider_model_id(void);
const char *provider_endpoint(void);
int provider_check(json_object *r, const char *method, const char *path);

#endif
