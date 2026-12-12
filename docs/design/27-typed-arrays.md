# 27 — Typed Dense Array Parts & Loop-Invariant Guard Hoisting

Status: draft (2026-12-12). Implements Note 26 Phase 2 and Stage 2 of [`docs/luajit-plan.md`](../luajit-plan.md).

## Problem

After Stage 1, the three largest gaps to LuaJIT are all array-heavy benchmarks (`RUNS=3 scripts/bench.sh`, wall clock):

| bench | luajit | lua2wasm (wall) | wall / luajit | What the hot loop still pays per element |
|---|---:|---:|---:|---|
| `nbody_arr` | 0.034 | 0.112 | **3.29×** | 7×/iter `emit_spec_probe`: `ref.test $LuaTable` + `alen` check + `$TArr` load + `ref.test $FMark` + `$FArr` load; 3×/iter `emit_ix_set_f` |
| `particles` | 0.104 | 0.307 | **2.95×** | Same double-indirection on `alive`, `life`, `px`, `py`, `vx`, `vy` + 11.4M checked ops on `if y > 600` (`y = 600` is an integer) |
| `spectralnorm` | 0.033 | 0.085 | **2.58×** | Per-iter `ref.test $LuaTable` + `alen` check + `$TArr` load + `$FMark` check + `$FArr` load on `x[j]` (~2.1 ns/iter vs LuaJIT's 0.85 ns/iter) |
| `fannkuch` | 0.214 | 0.336 | **1.57×** | `repeat ... until` loops aren't versioned (118.5M checked ops on `q1`, `qq`); `$TArr` + `i31ref` tag/untag + GC write barriers on every swap |

Two root causes:
1. **Double-indirected array storage.** Unboxed floats live in `$farr` *behind* a parallel `$TArr` holding `$g_fmark`, so every read/write touches two GC arrays and runs a `ref.test $FMark`. Integers live as `i31ref` / `$LuaInt` inside `$TArr` (requiring `ref.test i31` + shift + GC write barriers on stores).
2. **Unhoisted per-iteration guards.** Inside a loop `for i = lo, hi` indexing a loop-invariant table `t`, `ref.test $LuaTable`, backing-array load, and `i - 1 < alen` repeat on every iteration instead of once at loop entry.

In addition, **all three float-array benchmarks mix integer constants into float arrays**:
- `spectralnorm`: `u[i] = 1` initially, then overwritten with floats.
- `nbody_arr`: `bodies[1]` starts as `{0, 0, 0, 0, 0, 0, SOLAR_MASS}`, then becomes all floats after 1 step.
- `particles`: `px, py, vx, vy, life, size` start filled with `0`/`1`, and `emit(..., 300, ...)` stores integer `300` into `py[id]`.

A dense float array representation that demotes on any integer store would miss all three unless unobservable integer-to-float promotion handles them.

---

## Design

### 1. Representation on `$LuaTable` (`runtime/prelude/types.wat`)

Add two fields to `$LuaTable` (and its subtype `$LuaLayout` base fields in `src/codegen/layout.c`):

```wat
(type $I64Arr (array (mut i64)))
;; On $LuaTable:
(field $akind (mut i32))                 ;; 0 = AK_MIXED, 1 = AK_FLOAT, 2 = AK_INT
(field $iarr  (mut (ref null $I64Arr)))  ;; dense i64 backing store when $akind == AK_INT
```

Invariants:
- **`AK_MIXED` (0):** Identical to today. `$arr` (`$TArr`) is the source of truth, `$farr` is parallel unboxed float storage for `$g_fmark` slots, `$iarr` is null. Holes are allowed in `0..alen-1`.
- **`AK_FLOAT` (1):** `$alen` elements in `0..alen-1` are ALL unboxed Lua floats stored in `$farr` (`(ref $FArr)` with `array.len($farr) >= alen`). **No holes**, `$arr` is null, `$iarr` is null.
- **`AK_INT` (2):** `$alen` elements in `0..alen-1` are ALL unboxed Lua 64-bit integers stored in `$iarr` (`(ref $I64Arr)` with `array.len($iarr) >= alen`). **No holes**, `$arr` is null, `$farr` is null.

**Transitions:**
- **Birth / first append:**
  - An empty table `{}` starts as `AK_MIXED` with `$alen = 0`.
  - When `$alen == 0` and `$arr == null` and a write appends at key `1` (no metatable, no hash keys to absorb):
    - Float write (`$tab_set_ik_f` or `$LuaFloat` value): allocate `$farr`, set `$akind = AK_FLOAT`, `$alen = 1`.
    - Int write (`i31ref` or `$LuaInt`): allocate `$iarr`, set `$akind = AK_INT`, `$alen = 1`.
  - Positional list constructors (`{v1, ..., vn}`) whose analysis proves float-only (or float-promotable) or int-only allocate directly via `$tab_new_farr` / `$tab_new_iarr` with `array.new_fixed $FArr` / `array.new_fixed $I64Arr`.
- **In-kind mutations stay dense:**
  - `t[k] = float` (`1 <= k <= alen`) on `AK_FLOAT`: one `array.set $FArr`.
  - `t[k] = int` (`1 <= k <= alen`) on `AK_INT`: one `array.set $I64Arr`.
  - Append at `k == alen + 1` (no meta, no hash keys): grow `$farr`/`$iarr` if needed (`$farr_grow`/`$iarr_grow`), store, `$alen++`.
  - **Tail pop (`t[alen] = nil`)**: decrement `$alen` and stay `AK_FLOAT`/`AK_INT`! (Critical for `particles`'s `alive[i] = nil` and `depth[i] = nil`.)
- **Demotion (`$arr_demote`):**
  - Any other mutation that breaks the invariant — storing a non-float into `AK_FLOAT`, storing a non-int into `AK_INT`, clearing an interior slot `t[k] = nil` (`k < alen`), or `table.insert`/`remove`/`move` with non-matching value — calls `$arr_demote(t)` once:
    - From `AK_FLOAT`: allocates `$TArr` of `array.len($farr)`, fills `0..alen-1` with `$g_fmark`, sets `$akind = AK_MIXED` (reusing `$farr` in place!).
    - From `AK_INT`: allocates `$TArr` of `array.len($iarr)`, fills `0..alen-1` with `$make_int($iarr[i])`, nulls `$iarr`, sets `$akind = AK_MIXED`.
  - Generic readers (`$tab_get`, `$lua_index_ik`, `next`, `pairs`, `ipairs`, `table.concat`, `table.unpack`, `table.sort`) dispatch on `$akind` without demoting.

### 2. Unobservable Int-to-Float Promotion for Numeric Arrays (`src/codegen/layout.c`)

To keep `spectralnorm`'s `u`, `nbody_arr`'s `bodies[1]`, and `particles`'s `px/py/vx/vy/life/size` in `AK_FLOAT` despite integer constants (`0`, `1`, `300`):

- Track `exact_f64` on integer-typed expressions/values: true for `EXPR_INT` with `|v| <= 2^53` (propagated through assignments/parameters/returns when all incoming integer values are `exact_f64`).
- Run a conservative **subtype-observability** check (`sub_obs`) over `layout.c`'s nodes:
  - A node is `sub_obs` if any value read from it reaches: `math.type`, `tostring`, `print`, `io.write`, `..`, `//`, `%`, bitwise ops, `string.format` (except proven float specifiers `%f`/`%e`/`%g`/`%a`), `string.pack`, `string.char`, `utf8.char`, `error`, `warn`, a table key, or an escaped/unknown call or store.
  - Propagate `sub_obs` backwards through `+`, `-`, `*`, unary `-` (unless the other operand is proven `P_FLOAT`), and through locals/params/returns/fields/elements.
  - Do **not** propagate `sub_obs` across `/`, `^`, comparisons (`<`, `<=`, `>`, `>=`, `==`, `~=`), float-only `math.*` builtins, or `+`/`-`/`*` with a proven `P_FLOAT` operand.
- An unescaped array allocation site `S` whose `site[]` has `prim == (P_INT | P_FLOAT)` (no tables/funcs/other prims), `!sub_obs(S[])`, and all incoming integer stores `exact_f64` is marked **float-promoted**:
  - Its list constructor emits `$tab_new_farr` (converting integer constants to `f64`).
  - Integer-typed stores into a table proven to belong only to float-promoted sites convert `(f64.convert_i64_s v)` and emit the float-store path (`emit_ix_set_f`).
  - Under `--check-proofs`, any promoted integer store verifies `|v| <= 2^53`.

*(The same `exact_f64` + `sub_obs` rule also cleans up local `y = 600` in `bench/particles.lua:47` if applied to `fv_kill` in `stmt.c`, or directly in Stage 3.)*

### 3. Fast Inline Paths & Loop-Invariant Guard Hoisting (`src/codegen/arrays.c`, `src/codegen/stmt.c`)

#### A. Per-site inline dense fast paths (`emit_spec_probe`, `emit_ix_set_f`, `emit_ix_set_i`)
- **Speculated float read (`emit_spec_probe`, `!ints`):** Check `akind == AK_FLOAT` first -> single `(array.get $FArr $farr i)`! Fall back to existing `$TArr`/`$FMark` + `$spec_fl_slow` path if `akind != AK_FLOAT`.
- **Speculated int read (`emit_spec_probe`, `ints`):** Check `akind == AK_INT` first -> single `(array.get $I64Arr $iarr i)`! Fall back to `$TArr`/`i31`/`$LuaInt` if `akind != AK_INT`.
- **Unboxed float store (`emit_ix_set_f`):** Check `akind == AK_FLOAT` first -> single `(array.set $FArr $farr i f)`!
- **Unboxed int store (`emit_ix_set_i`, new):** For `t[k] = i` where `i` is `expr_is_int`: check `akind == AK_INT` and `k - 1 < alen` -> single `(array.set $I64Arr $iarr i val)` (no `i31` boxing, no `$TArr` write barrier!).

#### B. Loop-invariant table, backing-array, and bounds hoisting (`SpecLoop` in `src/codegen/stmt.c`)
For a versioned numeric `for` loop (`for i = lo, hi[, step]`):
1. Identify **loop-invariant table expressions** `t` (local or captured-box local not reassigned in the loop, e.g., `x` in `spectralnorm`, `px/py/vx/vy/life/alive` in `particles`, `p/q/s` in `fannkuch`, `bj` inside inner `j` or `bi` inside outer `i` in `nbody_arr`).
2. Check **backing-array stability**: nothing in the loop body can call unknown user code, demote `t`, or resize `t`'s backing array (stores to `t[k]` inside the loop only overwrite in-range slots with the matching kind, or `t` is read-only in the loop).
3. **At loop entry (before the inner loop header):**
   - Cast `t` to `(ref $LuaTable)` once, verify `akind == AK_FLOAT` (or `AK_INT`), extract `(local.set $hfa<k> (ref.as_non_null (struct.get $LuaTable $farr ...)))` (or `$hia<k>` for `$iarr`) and `(local.set $hal<k> (struct.get $LuaTable $alen ...))`.
   - **Bounds hoisting (when index is the loop counter `i` with constant step `±1`):** Verify `1 <= lo` and `hi <= alen` (or `lo <= alen && 1 <= hi` for negative step) once at loop entry!
   - If any entry guard fails, branch to the existing generic fallback (`$fv_N`).
4. **Inside the loop body:**
   - **Counter-indexed access (`x[j]`, `alive[i]`):** Literally `(array.get $FArr (local.get $hfa<k>) (i32.wrap_i64 (i64.sub (local.get $L<j>) (i64.const 1))))` — **one Wasm instruction** (plus V8's single bounds check, which Turboshaft can often eliminate or fold).
   - **Dynamic-indexed access (`px[id]`, `q[q1]`):** Check `(i64.ge_u (i64.sub id 1) (i64.extend_i32_u (local.get $hal<k>)))` -> `br_if $sr` (1 compare, no table cast, no `$LuaTable` load), then single `(array.get $FArr (local.get $hfa<k>) ...)`.
   - **In-kind store (`px[id] = x`, `bj[4] = v`, `q[q1] = q1`):** Same single bounds check + single `(array.set $FArr/$I64Arr ...)`.

### 4. Restartable Versioning for `repeat ... until` (`src/codegen/stmt.c`)

Extend `SpecLoop` / `emit_float_version` to `STMT_REPEAT`:
- Same structure as `STMT_WHILE` (`reentry = 1`, `again` label at loop end before jumping back to `$cont`, with the `until` condition evaluated inside the versioned body).
- Unlocks `fannkuch`'s flip loop (`repeat local qq = q[q1] ... until false`) and swap loop (`repeat q[i], q[j] = q[j], q[i] ... until i >= j`), turning 118.5M checked ops into typed `i64` ops over `AK_INT` arrays.

---

## Implementation Steps (each its own commit + `ctest` + wall-clock A/B)

| Step | Scope | Primary targets |
|---|---|---|
| **2.1** | Extend `SpecLoop` to `repeat ... until` + check `particles.lua:47` (`y = 600`) | `fannkuch`, `particles` |
| **2.2** | Runtime `AK_FLOAT` + `AK_INT` dense array parts (`types.wat`, `tables.wat`, `index.wat`, `tablib.wat`, `baselib.wat`) + `$tab_new_farr`/`$tab_new_iarr` + inline dense reads/writes (`arrays.c`, `stmt.c`) | `fannkuch`, `nbody_arr`, `particles`, `spectralnorm` |
| **2.3** | Unobservable int-to-float promotion for numeric array sites (`layout.c`, `expr.c`, `stmt.c`) | `spectralnorm` (`u`), `nbody_arr` (`bodies[1]`), `particles` (`px..size`) |
| **2.4** | Loop-invariant backing-array & bounds hoisting in `SpecLoop` (`stmt.c`) | `spectralnorm` -> ~0.04s, `nbody_arr` -> ~0.045s, `particles` -> ~0.15s, `fannkuch` -> ~0.20s |

---

## Testing & Invariants

New diff fixtures (run in default, `-O0`, `--loop-chunk=1`, `--check-proofs`, `--spec-fail`):
1. `spec_repeat`: `repeat ... until` with speculated int/float array reads, `break`, `return`, and restart on failure.
2. `dense_arrays`:
   - `AK_FLOAT` / `AK_INT` birth on append, overwrite, tail-pop (`t[#t] = nil`), growth past capacity.
   - Demotion on interior hole (`t[2] = nil`), cross-type store (`t[2] = "x"`, `t[2] = 1` into float, `t[2] = 1.5` into int), `table.insert`/`table.remove`/`table.move`/`table.sort`/`table.concat`/`table.unpack`, `pairs`/`ipairs`/`next`, `#t`, metatable `__index`/`__newindex`.
   - 64-bit integers past `i31ref` range (`math.maxinteger`, `math.mininteger`) round-tripping through `AK_INT` and demotion.
3. `array_promote_sound`: verifies int-vs-float subtype IS preserved when observed (`math.type`, `tostring`, `//`, `%`, `string.format("%d")`, `|n| > 2^53`), and promoted only when unobservable.
4. `hoist_array_bounds`: counter-indexed and dynamic-indexed hoisted reads/writes, out-of-range `hi > alen`, negative step `for i = n, 1, -1`, aliased table resize/demotion inside loop (must not hoist or must fall back cleanly).
5. `--check-proofs` checks: promoted integer range `|v| <= 2^53`, hoisted array kind and length invariants.
