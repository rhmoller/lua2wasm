# Design Note 28: Stage 3 — Function Specialization, `$lnum` Fast Paths, and Stdlib Lowering

## Motivation

Stage 2 closed the numeric-array gap (`fannkuch` 0.203s = 0.97× LuaJIT, `spectralnorm` 0.048s, `nbody_arr` 0.071s, `particles` 0.242s). Profiling the remaining gap with `--count` + `--explain` and phase timers shows four concrete, high-ROI bottlenecks:

| Benchmark | Current (wall) | LuaJIT | Top profiled bottlenecks |
|---|---:|---:|---|
| `oo` | 0.099s | 0.070s | 22.4M checked ops on `LK_NUM` fields `Vec.x`/`Vec.y` (all floats after step 1!), 8.4M checked ops in `Vec:scale(k)` (called with `1`, `-1`, `dt`) |
| `entities` | 0.158s | 0.079s | 2.6M checked ops in `Vec.__mul(a, s)` (`s` = `dt`, `90`, `300`), `Entity.update` `age` (`LK_NUM`), mixed `Vec.x`/`y` |
| `particles` | 0.242s | 0.103s | `table.sort` = 66.8ms (2.23M indirect calls + `$ArgArr` allocs + 4.46M boxed `py[a]` reads); `frand(lo, hi)` mixed params (2.7M checked ops); `if y > 600 then y = 600` (11.4M checked ops) |
| `strings` | 0.060s | 0.036s | `string.format("%5d:%8.3f:%s", ...)` = 42.8ms (100k Wasm->JS `$host_fmt_float` crossings + format reparsing); `s2:byte(i)` = 11.0ms (200k indirect method calls instead of inline byte load) |

---

## Design

### 1. Direct-Entry Cloning by Numeric Parameter Kind (`src/codegen/analysis.c`, `expr.c`, `module.c`)

Currently each user function `F` gets at most one direct entry `$user_<f>_da` / `$user_<f>_da1` whose parameter types are the *join* over all call sites: calling `Vec:scale(1)` and `Vec:scale(0.01)` collapses `k` to `anyref` (`REP_ANY`), and calling `frand(0, 6.283)` and `frand(20, 120)` collapses `lo`/`hi` to `anyref` and destroys `frand`'s float return type.

**Mechanism (100% exact Lua 5.5 semantics):**
- For a small non-vararg user function `F` (`n_params <= 4`, body AST small, no nested function definitions):
  - Collect up to `CLONE_MAX = 4` distinct numeric parameter signatures (`int`/`float`/`any` per param) observed across direct call sites where at least one parameter is `int` or `float` that was mixed in the default direct signature.
  - Emit a specialized clone `$user_<f>_c<k>` (both multi-return and single-return `_1` as needed) with those exact parameter types, running the existing local/return type inference under those parameter types.
  - Direct call sites whose argument types match clone `k` call `$user_<f>_c<k>` directly (still guarded by `$pc_fid` under `--check-proofs`).
- **Immediate wins:**
  - `frand(lo, hi)` gets `(i64, f64)`, `(i64, i64)`, `(f64, f64)` clones — **all returning raw `f64`** (eliminating 2.7M checked ops in `frand` + checked `math.cos`/`math.sin` in `particles`).
  - `Vec:scale(self, k)` gets `(anyref, i64)` and `(anyref, f64)` clones (`oo`).
  - `Vec.__mul(a, s)` gets `(anyref, i64)` and `(anyref, f64)` clones (`entities`).

### 2. Function-Level `$lnum == 0` Fast Path (`src/codegen/stmt.c`, `layout.c`)

`emit_float_version` already runs a raw-`f64` fast version of a loop when all `LK_NUM` layout fields it reads have `$lnum == 0`. Extend the exact same guard to **small non-looping functions** (`Vec:add`, `Vec:scale`, `Vec:len2`, `Vec.__sub`, `Vec.__mul`, `Vec:len`, `Vec:normalized`) that read `LK_NUM` fields and contain no user calls / metatables / side effects that can introduce an integer into those fields:
- Emit `(if (i32.eqz (i32.or $lnum_0 ...)) (then <float-typed body>) (else <generic body>))` at function entry (outlining the cold generic path when profitable).
- **100% exact Lua 5.5 semantics** — verified at runtime by the existing `$lnum` global counters!
- In `oo.lua`, after step 1 of 2,000, `$lnum_x == 0 && $lnum_y == 0` forever, eliminating 22.4M checked ops in `Vec:add`, `Vec:scale`, and `Vec:len2`.

### 3. Specialized `table.sort(t, cmp)` for Statically Known Comparators (`src/codegen/stmt.c`, `expr.c`, `runtime/prelude/tablib.wat`)

When `table.sort(t, cmp)` has a statically known user function `cmp` (via `layout_call_target` / `closure_known`, 2-arg non-vararg, no metatable on `t`):
- Emit a specialized module-level `$tsort_<k>(param $tv anyref) (param $cmp (ref $LuaClosure))` function implementing the same introsort/heapsort over `$t`'s array part as `$builtin_table_sort`, calling `$cmp`'s direct entry (`$user_<f>_da1`, or an `(i64, i64)` clone when `t` is `AK_INT` / `i31`!) directly with **zero `$ArgArr` allocations and zero indirect calls**.
- If `t` is not a plain table without metatable or `cmp` returns an invalid ordering, fall back cleanly or raise the exact Lua error `"invalid order function for sorting"`.
- In `particles.lua`: `table.sort(depth, function(a, b) return py[a] < py[b] end)` eliminates 2.23M `$ArgArr` allocations, 2.23M indirect calls, and 4.46M boxed `py[a]`/`py[b]` reads.

### 4. String Method Direct Lowering & Constant `string.format` (`src/codegen/expr.c`, `layout.c`, `runtime/prelude/string.wat`)

1. **String method lowering (`s:byte`, `s:sub`, `s:upper`, `s:lower`, `s:len`, `s:rep`, `s:reverse`, `s:find`, `s:gsub`):**
   - When `layout_is_string(c, recv)` proves `recv` is `P_STR`-only (and `string` lib is frozen, no `debug` metatable), route `EXPR_METHOD_CALL` directly to the frozen `string.*` builtin fast path (`emit_builtin_call`) with `recv` prepended as arg 0!
   - Add an inline fast path for 2-arg `string.byte(s, i)` (and `s:byte(i)`): bounds-checked `(array.get_u $Bytes ...)` returning typed `i64` when in range, falling back to `$builtin_string_byte` otherwise. Cuts `strings.lua` `byte_loop` from 11.0ms to < 0.5ms.
2. **Fast pure-Wasm `%f` formatting & constant `string.format` lowering:**
   - Add `$fmt_f64_fixed_fast` in `runtime/prelude/string.wat`: for `%[flags][width].[prec]f` (`0 <= prec <= 9`, finite `|x| < 1e12`), compute `scaled = fabs(x) * 10^prec` and `r = f64.nearest(scaled)`; when `fabs(scaled - r) < 0.49999` (strictly away from any half-way tie where 1-ULP scaling error could affect rounding), format `i64.trunc_f64_u(r)` directly in Wasm with zero JS boundary crossings; otherwise delegate to `$host_fmt_float` for exact `printf` rounding.
   - For `string.format(lit, a1, ...)` with a constant format string (`%d`/`%i`/`%u`/`%x`/`%X`, `%f`, `%s`, `%%`), compile the format string at compile time into direct builder appends (`$buf_push_bytes`, `$buf_fmt_int`, `$buf_fmt_f64`, `$buf_push_str`) — no runtime format-string parser, no `$ArgArr` allocation, no `$host_fmt_float` calls on common floats.

---

## Implementation Steps (each its own commit + `ctest` + A/B benchmark)

| Step | Scope | Primary targets |
|---|---|---|
| **3.1** | Direct-entry cloning by numeric param kind + function-level `$lnum == 0` fast path | `oo`, `entities`, `particles` (`frand`) |
| **3.2** | Specialized `table.sort(t, cmp)` for statically known comparators | `particles` (`sort` 66.8ms -> ~20ms) |
| **3.3** | String method direct lowering (`s:byte`, `s:sub`, etc.) + inline `string.byte` + pure-Wasm fast `%f` & compiled constant `string.format` | `strings` (0.060s -> ~0.030s) |
| **3.4** | `particles.lua:47` (`y = 600`) float-view preservation + Stage 3 full benchmark & doc update | `particles` (0.242s -> ~0.150s) |
