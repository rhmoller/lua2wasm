#!/usr/bin/env bash
# --dump-layouts (src/codegen/layout.c, design note 26 phase 0):
#   - the dump of tests/layout/*.lua matches its golden (<name>.txt); REGEN=1
#     rewrites them;
#   - for every fixture, diff case and benchmark the analysis finishes, and
#     the dump changes nothing about the emitted module.
set -uo pipefail
BIN="$1"; SRC_DIR="$2"; BUILD_DIR="$3"
cd "$SRC_DIR"
OUT="$BUILD_DIR/layouts"
mkdir -p "$OUT"
fail=0

for lua in tests/layout/*.lua; do
    name="${lua%.lua}"
    "$BIN" --dump-layouts "$lua" 2>"$OUT/$(basename "$name").txt"
    if [[ "${REGEN:-}" == 1 ]]; then cp "$OUT/$(basename "$name").txt" "$name.txt"; continue; fi
    if ! diff -u "$name.txt" "$OUT/$(basename "$name").txt"; then echo "FAIL: $name.txt" >&2; fail=1; fi
done

for lua in tests/fixtures/*.lua tests/diff/cases/*.lua bench/*.lua; do
    "$BIN" "$lua" -o "$OUT/plain.wat" 2>/dev/null || continue
    if ! timeout 20 "$BIN" --dump-layouts "$lua" -o "$OUT/dumped.wat" 2>"$OUT/dump.txt"; then
        echo "FAIL: --dump-layouts failed on $lua" >&2
        tail -3 "$OUT/dump.txt" >&2
        fail=1
        continue
    fi
    if ! cmp -s "$OUT/plain.wat" "$OUT/dumped.wat"; then
        echo "FAIL: --dump-layouts changed the module of $lua" >&2
        fail=1
    fi
done
exit $fail
