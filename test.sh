#!/bin/sh
# Copyright (C) 2026 Soloua authors
# SPDX-License-Identifier: LGPL-3.0-or-later

# Offline end-to-end regression tests: no network, no API key.
set -eu
cd "$(dirname "$0")"
exec python3 tests/soloua_tests.py ./soloua
