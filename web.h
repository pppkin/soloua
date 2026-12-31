/*
  Copyright (C) 2026 Soloua authors
  SPDX-License-Identifier: LGPL-3.0-or-later

  soloua-web front end: HTTP broker (web.c) and its per-pane engine worker
  (worker.c). Both drive the engine only through libsoloua.h.
*/
#ifndef SOLOUA_WEB_H
#define SOLOUA_WEB_H

int web_broker_main(int argc, char **argv);
int web_worker_main(int argc, char **argv);

#endif
