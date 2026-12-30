/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  Soloua plugin ABI (version 1).

  A plugin is a shared library (.so on Linux, .so or .dylib on macOS) that
  exports one or more fixed hook symbols:

    int soloua_hook_user_prompt(const soloua_api *api, const char *ctx_json);
    int soloua_hook_pre_tool(const soloua_api *api, const char *ctx_json);
    int soloua_hook_post_tool(const soloua_api *api, const char *ctx_json);
    int soloua_hook_turn_end(const soloua_api *api, const char *ctx_json);

  Each hook receives a JSON context and returns 0 on success or nonzero on
  error. A hook reports a decision by calling api->set_result(); not calling
  it (or passing NULL) means "no change". All strings are UTF-8 and borrowed
  for the duration of the callback unless documented otherwise.

  An optional exported data symbol supplies metadata:

    const soloua_plugin_desc soloua_plugin = { ... };

  Build plugins without linking against Soloua; the api vtable is passed in.
*/
#ifndef SOLOUA_PLUGIN_H
#define SOLOUA_PLUGIN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SOLOUA_PLUGIN_ABI 1u

/* Runtime hook failures (crash, timeout, invalid decision) deny pre_tool. */
#define SOLOUA_PLUGIN_FAIL_CLOSED 1u

typedef struct soloua_api {
  uint32_t abi_version; /* SOLOUA_PLUGIN_ABI */
  uint32_t size;        /* sizeof(soloua_api); future fields are appended */
  void *ctx;            /* host-private, pass back to callbacks */

  /*
    Call a tool synchronously. The hook's own tool calls do not trigger hooks.

    args_json must be a JSON object string. The returned pointer is a borrowed
    JSON result envelope:
      {"text": "...", "is_error": false, "structured": ...}
    ("structured" is optional.) The pointer is valid until the next call_tool
    or until the hook returns. NULL means a host/IPC failure.
  */
  const char *(*call_tool)(void *ctx, const char *name, const char *args_json);

  /*
    Set the hook's decision JSON. The host copies the string immediately, so
    the caller keeps ownership. Pass NULL to clear/no decision.
  */
  void (*set_result)(void *ctx, const char *decision_json);
} soloua_api;

typedef struct soloua_plugin_desc {
  uint32_t abi_version; /* SOLOUA_PLUGIN_ABI */
  uint32_t size;        /* sizeof(soloua_plugin_desc) */
  const char *name;     /* optional display name; defaults to the file name */
  const char *description;
  uint32_t flags;       /* SOLOUA_PLUGIN_FAIL_CLOSED */
  uint32_t timeout_ms;  /* per hook deadline; 0 means the default (10000) */
} soloua_plugin_desc;

#ifdef __cplusplus
}
#endif

#endif
