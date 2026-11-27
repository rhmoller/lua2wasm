#!/usr/bin/env bash
# --count / --explain --counts (src/codegen/count.c):
#   - the report on tests/count/*.lua, ranked by counts, matches its goldens
#     (<name>.txt, <name>.jsonl); REGEN=1 rewrites them;
#   - for every e2e fixture, a --count build prints what the plain build
#     prints and exits the same way, writes a counts file whatever the exit
#     path, and an --explain build of the same program accepts those counts
#     (it assigns the same site ids, so the fingerprints agree);
#   - counts from another build are refused.
set -uo pipefail
BIN="$1"; SRC_DIR="$2"; BUILD_DIR="$3"
cd "$SRC_DIR"
OUT="$BUILD_DIR/count"
mkdir -p "$OUT"
fail=0
run() { node --experimental-wasm-exnref runtime/host.mjs "$@" </dev/null; }

check() { # golden, actual
    if [[ "${REGEN:-}" == 1 ]]; then cp "$2" "$1"; return; fi
    if ! diff -u "$1" "$2"; then echo "FAIL: $1" >&2; fail=1; fi
}

for lua in tests/count/*.lua; do
    name="${lua%.lua}"
    base="$(basename "$name")"
    "$BIN" --count "$lua" -o "$OUT/$base.wasm" || { echo "FAIL: compile $lua" >&2; fail=1; continue; }
    LUA2WASM_COUNTS="$OUT/$base.counts" run "$OUT/$base.wasm" >/dev/null
    "$BIN" --explain --counts="$OUT/$base.counts" "$lua" 2>"$OUT/$base.txt"
    check "$name.txt" "$OUT/$base.txt"
    "$BIN" --explain=json --counts="$OUT/$base.counts" "$lua" 2>"$OUT/$base.jsonl"
    check "$name.jsonl" "$OUT/$base.jsonl"
done

for lua in tests/fixtures/*.lua; do
    "$BIN" "$lua" -o "$OUT/plain.wasm" 2>/dev/null || continue
    "$BIN" --count "$lua" -o "$OUT/counted.wasm" || { echo "FAIL: --count compile of $lua" >&2; fail=1; continue; }
    rm -f "$OUT/c.counts"
    run "$OUT/plain.wasm" >"$OUT/want.out" 2>/dev/null
    echo "exit $?" >>"$OUT/want.out"
    LUA2WASM_COUNTS="$OUT/c.counts" run "$OUT/counted.wasm" >"$OUT/got.out" 2>/dev/null
    echo "exit $?" >>"$OUT/got.out"
    if ! cmp -s "$OUT/want.out" "$OUT/got.out"; then
        echo "FAIL: --count changed what $lua does" >&2
        diff -a "$OUT/want.out" "$OUT/got.out" | head -10 >&2
        fail=1
        continue
    fi
    if [[ ! -s "$OUT/c.counts" ]]; then
        echo "FAIL: no counts written for $lua" >&2; fail=1; continue
    fi
    if ! "$BIN" --explain --counts="$OUT/c.counts" "$lua" 2>"$OUT/report.txt"; then
        echo "FAIL: --explain refused the counts of $lua:" >&2
        tail -1 "$OUT/report.txt" >&2
        fail=1
    fi
done

# Counts from another build (here, -O0 has other sites) are refused.
first="$(ls tests/count/*.lua | head -1)"
if "$BIN" -O0 --explain --counts="$OUT/$(basename "${first%.lua}").counts" "$first" 2>/dev/null; then
    echo "FAIL: counts from another build were accepted" >&2
    fail=1
fi
exit $fail
