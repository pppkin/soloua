/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua engine internals shared by the engine modules (engine.c, config.c,
  provider.c, session.c, skills.c, agent.c, ops.c).
  Front ends include libsoloua.h; other modules include soloua.h.
*/
#ifndef SOLOUA_ENGINE_H
#define SOLOUA_ENGINE_H

#include "soloua.h"

/* Active context fields (engine.c owns SOLOUA_CUR). */
#define EP (SOLOUA_CUR->ep)
#define KEY (SOLOUA_CUR->key)
#define MOD (SOLOUA_CUR->mod)
#define RSN (SOLOUA_CUR->rsn)
#define SYS (SOLOUA_CUR->sys)
#define SF (SOLOUA_CUR->sf)
#define SDIR (SOLOUA_CUR->sdir)
#define UA (SOLOUA_CUR->ua)
#define SESS_HDR (SOLOUA_CUR->sess_hdr)
#define TEMP (SOLOUA_CUR->temp)
#define STREAM (SOLOUA_CUR->stream)
#define VERBOSE (SOLOUA_CUR->verbose)
#define CFG_NO_COLOR (SOLOUA_CUR->no_color)
#define REASONING_COLOR (SOLOUA_CUR->reasoning_color)
#define TOOL_COLOR (SOLOUA_CUR->tool_color)
#define CFG_SRC (SOLOUA_CUR->cfg_src)
#define CFG_FILE (SOLOUA_CUR->cfg_file)
#define CFG_FILE_LOADED (SOLOUA_CUR->cfg_file_loaded)
#define CFG_FILE_ARG (SOLOUA_CUR->cfg_file_arg)
#define UCMDS (SOLOUA_CUR->ucmds)
#define NUCMD (SOLOUA_CUR->nucmd)
#define CUCMD (SOLOUA_CUR->cucmd)
#define SKILLS (SOLOUA_CUR->skills)
#define NSKILL (SOLOUA_CUR->nskill)
#define CSKILL (SOLOUA_CUR->cskill)
#define MODELS (SOLOUA_CUR->models)
#define NMODELS (SOLOUA_CUR->nmodels)

/* Configuration defaults */
#define DEFAULT_USER_AGENT "soloua/" SOLOUA_VERSION
#define DEFAULT_SESSION_HEADER "x-opencode-session"
#define DEFAULT_ENDPOINT "https://example.com"
#define DEFAULT_MODEL "model-id"
#define DEFAULT_REASON "high"
#define DEFAULT_TIMEOUT 120
#define DEFAULT_TEMP 0.7
#define DEFAULT_RESERVE_TOKENS 16384
#define DEFAULT_CUT_AT 0.9

/* Config keys index cfg_src and the schema table (config.c). */
typedef enum {
  CK_ENDPOINT, CK_API_KEY, CK_MODEL, CK_REASONING, CK_TEMPERATURE,
  CK_TIMEOUT, CK_SYSTEM_PROMPT, CK_TMPDIR, CK_USER_AGENT,
  CK_SESSION_HEADER, CK_SHELL, CK_NO_COLOR, CK_REASONING_COLOR, CK_TOOL_COLOR,
  CK_VERBOSE, CK_STREAM, CK_CONTEXT_WINDOW,
  CK_RESERVE_TOKENS, CK_CUT_AT, CFG_COUNT
} CFG_KEY;

enum {
  CFG_SRC_DEFAULT = 0,
  CFG_SRC_CONFIG,
  CFG_SRC_ENV,
  CFG_SRC_SESSION,
  CFG_SRC_RUNTIME
};

/* The source table in soloua_ctx must hold every CFG_KEY. */
typedef char cfg_src_size_check[CFG_COUNT <= (int)sizeof(((soloua_ctx *)0)->cfg_src) ? 1 : -1];

/* Shared helpers (engine.c) */
void emit_text(const char *type, const char *text);
void emit_type(const char *type);
json_object *ev_new(const char *type);
int parse_bool_value(const char *s, int *out);
int parse_double_value(const char *s, double *out);
void provider_error_msg(const char *method, const char *path, const char *msg, const char *body);
void setstr(char **slot, const char *v);

/* Configuration (config.c) */
char *config_init_text(void);
char *config_path_text(void);
char *config_schema_text(void);
char *config_show_text(void);
void load_config_file(void);
void load_defaults(void);
void load_env_overrides(void);

/* Provider (provider.c) */
json_object *hq_chat(const char *body, int *live);
char *request_body(void);

/* Session (session.c) */
void create_session(void);
void ensure_session_id(int force);
int session_create_child(const char *parent_id, const char *model, char *id_out, size_t n);
int export_session(const char *path);
void fork_session(const char *name);
void free_models(void);
void record_usage(json_object *u);
void usage_totals(long long *pt, long long *ct, long long *tt, int *reqs);
void refresh_models(void);
void refresh_system_message(void);
void reset_current_session(const char *name);
int resume_session(const char *arg);
int session_attach(const char *id);
int session_json_name(const char *name, size_t *stem_len);
void session_load(void);
void session_tails(const char **last_user, const char **last_assistant);
json_object *sessions_list(void);
json_object *sessions_list_at(const char *dir);
void sync_globals_from_session(void);
void sync_session_defaults(void);

/* Skills and custom commands (skills.c) */
SKILL *find_skill_n(const char *name, size_t n);
UCMD *find_user_command_n(const char *name, size_t n);
void free_skills(void);
void free_user_commands(void);
void load_skills(void);
void load_user_commands(void);

/* Agent loop (agent.c) */
int ask(const char *in, json_object *images);

#endif
