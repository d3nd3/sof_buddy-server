#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
g++ -std=gnu++17 -Wall -Wextra -Werror \
    -I../../../include \
    -o "$out/test_tick_gate" test_tick_gate.cpp
"$out/test_tick_gate"
