#!/usr/bin/env bash
# Read-only stdlib (module.c, compute_frozen): in a globally closed program
# that never stores into the stdlib, a read of `math.max` or `print` is the
# builtin's closure global, not a _G probe plus a field lookup. A program
# that stores into a library (or reaches _G) keeps the lookups. Behaviour is
# covered by the frozen_* cases of tests/diff.
set -euo pipefail
BIN="$1"; SRC_DIR="$2"; BUILD_DIR="$3"
W="$BUILD_DIR/frozen_stdlib"
mkdir -p "$W"
LOOKUP='(call $tab_get (ref.as_non_null (global.get $g_globals))'
# The user code of a module, as a file: grep -q on a pipe exits at its first
# match, and under pipefail the writer's SIGPIPE would fail the check.
user_code() { sed -n '/@@SECTION:user-code@@/,$p' "$1" >"$1.user"; }

printf 'local s = 0\nfor i = 1, 9 do s = s + math.max(i, 3) + string.byte("abc", 1 + i %% 3) end\nprint(s)\n' >"$W/frozen.lua"
"$BIN" "$W/frozen.lua" -o "$W/frozen.wat"
user_code "$W/frozen.wat"
if grep -qF "$LOOKUP" "$W/frozen.wat.user"; then
    echo "FAIL: a frozen program still looks up globals:" >&2
    grep -F -A1 "$LOOKUP" "$W/frozen.wat.user" >&2
    exit 1
fi
for want in math_max string_byte print; do
    grep -qF "(global.get \$g_builtin_$want)" "$W/frozen.wat.user" ||
        { echo "FAIL: no closure-global read of $want" >&2; exit 1; }
done

for thaw in 'string.byte = string.len' 'local s = string' '_G.x = 1' 'print = print'; do
    printf '%s\nprint(math.max(1, 2), string.byte("a"))\n' "$thaw" >"$W/thawed.lua"
    "$BIN" "$W/thawed.lua" -o "$W/thawed.wat"
    user_code "$W/thawed.wat"
    grep -qF "$LOOKUP" "$W/thawed.wat.user" ||
        { echo "FAIL: \`$thaw\` left every stdlib read frozen" >&2; exit 1; }
done
echo "ok: frozen stdlib reads skip _G; stores and _G thaw them"
