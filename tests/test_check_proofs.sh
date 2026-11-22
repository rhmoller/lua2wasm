#!/usr/bin/env bash
# --check-proofs: with integer `+` made wrong inline on purpose
# (--check-proofs=selftest), a typed and a checked (maybe-typed) `+` each trap
# with a message naming the line, and pcall can't catch it. Correct code under
# --check-proofs is covered by the test_e2e_proofs_* loop and
# test_diff_reference_proofs.
set -euo pipefail
BIN="$1"; SRC_DIR="$2"; BUILD_DIR="$3"
HOST="$SRC_DIR/runtime/host.mjs"
W="$BUILD_DIR/check_proofs"
mkdir -p "$W"

expect_trap() { # name, lua source, expected stderr line
    printf '%s\n' "$2" >"$W/$1.lua"
    "$BIN" --check-proofs=selftest "$W/$1.lua" -o "$W/$1.wasm"
    if node --experimental-wasm-exnref "$HOST" "$W/$1.wasm" >"$W/$1.out" 2>"$W/$1.err"; then
        echo "FAIL: $1: the module ran to the end" >&2; cat "$W/$1.out" >&2; exit 1
    fi
    if [[ "$(head -1 "$W/$1.err")" != "$3" ]]; then
        echo "FAIL: $1: want on stderr: $3" >&2; cat "$W/$1.err" >&2; exit 1
    fi
    if grep -q '^false' "$W/$1.out"; then
        echo "FAIL: $1: pcall caught a failed proof" >&2; exit 1
    fi
}

expect_trap typed 'print(pcall(function()
  local n = 0
  for i = 1, 3 do n = n + i end
  return n
end))' "lua2wasm --check-proofs: typed:3: \`+\` gave -1 inline, but the runtime gives 1"

expect_trap checked 'local t = {4, 5}
local s = 0
for i = 1, #t do s = s + t[i] end
print(s)' "lua2wasm --check-proofs: checked:3: \`+\` gave -4 inline, but the runtime gives 4"

# Without the deliberate bug the same programs run to the end.
"$BIN" --check-proofs "$W/checked.lua" -o "$W/ok.wasm"
[[ "$(node --experimental-wasm-exnref "$HOST" "$W/ok.wasm")" == 9 ]] || { echo "FAIL: checked program" >&2; exit 1; }
echo "ok: a failed proof traps with its line; correct code runs"
