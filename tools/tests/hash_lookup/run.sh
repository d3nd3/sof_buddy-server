#!/usr/bin/env bash
# Host-side tests for src/features/cpu_optimizations/hash_lookup/index.cpp.
#
# The index is compiled 32-bit so the engine's pointer sizes and node offsets
# match, and driven against a synthetic image with the real list-head RVAs.
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
g++ -m32 -std=gnu++17 -g -fno-strict-aliasing \
    -I../../../include \
    -I../../../src/features/cpu_optimizations/hash_lookup \
    -o "$out/test_hash_lookup" test_hash_lookup.cpp
"$out/test_hash_lookup"
