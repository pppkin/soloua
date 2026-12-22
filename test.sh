#!/bin/sh
# Offline end-to-end regression tests: no network, no API key.
set -eu
cd "$(dirname "$0")"
exec python3 tests/soloua_tests.py ./soloua
