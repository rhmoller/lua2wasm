#!/usr/bin/env bash
# --explain: the report on tests/explain/*.lua matches its goldens (<name>.txt
# for the text report, <name>.jsonl for --explain=json when present), and for
# every e2e fixture the report changes nothing about the emitted module, names
# no `unknown` cause (a reason the explainer failed to record), and is valid
# JSON line by line. REGEN=1 rewrites the goldens.
set -euo pipefail
BIN="$1"; SRC_DIR="$2"; BUILD_DIR="$3"
cd "$SRC_DIR"
OUT="$BUILD_DIR/explain"
mkdir -p "$OUT"
fail=0

check() { # golden, actual
    if [[ "${REGEN:-}" == 1 ]]; then cp "$2" "$1"; return; fi
    if ! diff -u "$1" "$2"; then echo "FAIL: $1" >&2; fail=1; fi
}

for lua in tests/explain/*.lua; do
    name="${lua%.lua}"
    base="$(basename "$name")"
    "$BIN" --explain "$lua" 2>"$OUT/$base.txt"
    check "$name.txt" "$OUT/$base.txt"
    if [[ -f "$name.jsonl" || "${REGEN:-}" == 1 ]]; then
        "$BIN" --explain=json "$lua" 2>"$OUT/$base.jsonl"
        check "$name.jsonl" "$OUT/$base.jsonl"
    fi
done

for lua in tests/fixtures/*.lua tests/explain/*.lua; do
    for opt in -O1 -O0; do
        "$BIN" $opt "$lua" -o "$OUT/plain.wat" 2>/dev/null || continue
        "$BIN" $opt --explain=json "$lua" -o "$OUT/explained.wat" 2>"$OUT/report.jsonl"
        if ! cmp -s "$OUT/plain.wat" "$OUT/explained.wat"; then
            echo "FAIL: --explain changed the module of $lua ($opt)" >&2
            fail=1
        fi
        if grep -q '"cause":"unknown"' "$OUT/report.jsonl"; then
            echo "FAIL: an entry with no recorded reason for $lua ($opt):" >&2
            grep '"cause":"unknown"' "$OUT/report.jsonl" >&2
            fail=1
        fi
        if ! node -e 'for (const l of require("fs").readFileSync(process.argv[1], "utf8").split("\n")) if (l) JSON.parse(l)' \
            "$OUT/report.jsonl"; then
            echo "FAIL: --explain=json of $lua ($opt) is not JSON lines" >&2
            fail=1
        fi
    done
done
exit $fail
