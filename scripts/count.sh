#!/usr/bin/env bash
# Execution counts of a Lua program's slow sites: compile it with --count, run
# it, and print the --explain report ranked by how often each site ran rather
# than by whether it sits in a loop (see docs/perf-backlog.md, "Measuring").
#
#   scripts/count.sh bench/oo.lua                 # report on stderr
#   JSON=1 scripts/count.sh bench/oo.lua          # --explain=json
#   L2W_FLAGS=-O0 scripts/count.sh ...            # extra compiler flags
#   L2W_BIN=/path/to/lua2wasm scripts/count.sh ...
#
# The program's own output goes to /dev/null unless SHOW=1. Counting adds an
# increment per site, so the run is slower than a plain build's.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
src="${1:?usage: scripts/count.sh FILE.lua}"
bin="${L2W_BIN:-$root/build/lua2wasm}"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
# shellcheck disable=SC2086  # L2W_FLAGS: extra compiler flags, word-split
"$bin" "$src" ${L2W_FLAGS:-} --count -o "$tmp/prog.wasm"
if [[ "${SHOW:-}" == 1 ]]; then out=/dev/stdout; else out=/dev/null; fi
LUA2WASM_COUNTS="$tmp/prog.counts" \
    node --experimental-wasm-exnref "$root/runtime/host.mjs" "$tmp/prog.wasm" >"$out" || true
mode=--explain
[[ "${JSON:-}" == 1 ]] && mode=--explain=json
# shellcheck disable=SC2086
"$bin" "$src" ${L2W_FLAGS:-} "$mode" --counts="$tmp/prog.counts"
