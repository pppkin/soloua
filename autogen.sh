#!/bin/sh
# Copyright (C) 2026 Soloua authors
# SPDX-License-Identifier: LGPL-3.0-or-later

# Generate configure and config.h.in from configure.ac (autoconf only; no
# automake/libtool).
set -eu
cd "$(dirname "$0")"
autoheader --force
exec autoconf --force
