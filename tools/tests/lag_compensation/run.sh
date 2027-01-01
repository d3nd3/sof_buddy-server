#!/usr/bin/env bash
# Host-side tests for src/features/lag_compensation: the arithmetic in
# lag_compensation_logic.h. No server, no Wine, no engine headers.
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
out="${TMPDIR:-/tmp}/lag_compensation_test"
mkdir -p "$out"
g++ -std=c++17 -Wall -Wextra -Werror \
    -I"$root/src/features/lag_compensation" \
    -o "$out/test_lag_compensation" "$root/tools/tests/lag_compensation/test_lag_compensation.cpp"
"$out/test_lag_compensation"
