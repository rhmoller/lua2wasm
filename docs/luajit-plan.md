# Approaching LuaJIT Speed — Notes & High-Level Plan

Snapshot: 2026-12-12 (measured against `HEAD` `53836a8`, Node 26 / V8, `RUNS=3 scripts/bench.sh`).
Complements [`perf-backlog.md`](perf-backlog.md) and [`design/26-table-layouts.md`](design/26-table-layouts.md).

## Goal

Bring `lua2wasm` from "faster than reference Lua 5.5" to **approaching LuaJIT** (~1.0–1.3× wall clock across `bench/*.lua`), while preserving our lead on trace-hostile workloads (`vectors`, `binarytrees`, `closures`) and maintaining full Lua 5.5 semantic fidelity (`run(compile(p)) == lua5.5(p)`).

---

## Baseline vs LuaJIT (2026-12-12)

Wall clock (`LUA2WASM_CLOCK=wall`) is the fair comparison against single-threaded `lua5.5` and `luajit` (`os.clock()` on V8 includes background compiler and parallel GC threads).

| bench | lua5.5 | luajit | lua2wasm (wall) | wall / luajit | Primary measured bottleneck |
|---|---:|---:|---:|---:|---|
| `vectors` | 1.084 | 0.527 | **0.206** | **0.39×** | Ahead of LuaJIT; 75 GC events from temporary `Vec3`s |
| `binarytrees` | 0.355 | 0.175 | **0.091** | **0.52×** | Ahead of LuaJIT |
| `closures` | 0.076 | 0.051 | **0.040** | **0.78×** | Ahead of LuaJIT |
| `tilemap` | 0.296 | 0.130 | 0.163 | **1.25×** | Dynamic string keys (`g[k]`, `closed[k]`), small table allocs, `<=`/`~=` checked ops |
| `oo` | 0.459 | 0.071 | 0.100 | **1.41×** | Mixed int/float fields (`Vec.x/y`), 69 GC events from `Vec` temps |
| `fannkuch` | 0.820 | 0.209 | 0.333 | **1.59×** | `repeat ... until` unversioned (118.5M checked ops), boxed `$TArr` probes |
| `nbody` | 0.438 | 0.038 | 0.062 | **1.63×** | V8 inlining budget starved by generic loop copy; repeated `ref.cast`s |
| `strings` | 0.067 | 0.037 | 0.062 | **1.68×** | `string.format` parsing, `$match_pat` interpreter, 2-object strings + GC |
| `entities` | 0.685 | 0.075 | 0.157 | **2.09×** | 115 GC events from `Vec` temps, mixed int/float fields, polymorphic `:update` |
| `hashtab` | 0.103 | 0.030 | 0.075 | **2.50×** | 3–4 object hash lookup chain (`Table -> Shape -> idx -> keys -> vals`), string allocs |
| `spectralnorm` | 0.945 | 0.034 | 0.104 | **3.06×** | Per-iter `$spec_fl` double indirection (`$TArr -> $FMark -> $FArr`), unhoisted bounds |
| `particles` | 0.601 | 0.104 | 0.340 | **3.27×** | `$spec_fl`/`$spec_i` double indirection, inlining budget, `table.sort` (13% + GC), line 46 leak |
| `nbody_arr` | 0.389 | 0.034 | 0.119 | **3.50×** | `$spec_fl` 7×/iter double indirection, 10.7 KB `advance` starving inlining |

---

## Measured Evidence

### 1. V8 inlining budget A/B (`--wasm-inlining-budget=50000`, wall clock)

| bench | default | big inline budget | takeaway |
|---|---:|---:|---|
| `nbody` | 0.063 | **0.043** | **Within 13% of LuaJIT (0.038s)** solely by unblocking inlining of 4 `$lacc*` setters |
| `nbody_arr` | 0.121 | 0.126 | Bottlenecked on per-element `$spec_fl` work, not call overhead |
| `spectralnorm` | 0.106 | 0.108 | `$spec_fl` and `A` already inline; bottlenecked on double-indirection work |
| `particles` | 0.338 | 0.339 | Bottlenecked on per-element work, checked ops, and `table.sort` |
| `fannkuch` | 0.339 | 0.333 | Bottlenecked on unversioned `repeat` loops + array probes |
| `entities` | 0.162 | 0.161 | Bottlenecked on `Vec` allocations and mixed-field tag checks |
| `oo` | 0.104 | 0.104 | Bottlenecked on `Vec` allocations and mixed-field tag checks |

### 2. Allocation pressure (`--trace-gc`, Scavenge + Mark-Compact events)

V8's Turboshaft backend does **not** perform escape analysis / allocation sinking on WasmGC `struct.new`:

| bench | GC events | Main allocation source |
|---|---:|---|
| `entities` | 115 | Per-frame `Vec` temporaries (`pos - self.pos`, `vel * dt`, `:normalized()`) |
| `vectors` | 75 | Per-operation `Vec3` temporaries in Rodrigues rotation / `lerp` |
| `oo` | 69 | `Vec.new` temporaries in `Particle:step` (`pos + vel:scale(...)`) |
| `particles` | 33 | `table.sort` comparator boxing 4.4M floats via generic `lua_index` + closures |
| `hashtab` | 9 | 100k `"key" .. i` strings (2 GC objects each) + 100k `{i}` tables |
| `strings` | 9 | Short strings, `gmatch` captures, `string.format` results |

### 3. Hot-code anatomy (from `scripts/profile.sh`, `scripts/count.sh`, and WAT inspection)

- **Function bloat from in-function loop versioning:** Putting the generic fallback loop inside the same Wasm function bloats `nbody`'s `$user_0_da1` to 7,283 bytes (budget cap = 8,011 -> only 728 bytes for inlining), `nbody_arr`'s `$user_0_da1` to 10,693 bytes, and `particles`'s `$ol_2` to 9,783 bytes.
- **Array read cost inside typed loops (`$spec_fl` / `$spec_i`):** Every read currently checks `$g_spec_every` (even without `--spec-fail`), `ref.test`/`ref.cast $LuaTable`, `k - 1 < alen`, loads `$arr[k-1]`, checks `$FMark`/`i31`, and then loads `$farr[k-1]`. On `spectralnorm`, LuaJIT takes 0.85 ns/iter (~3.4 cycles, `divsd`-bound) vs our 2.6 ns/iter (~10.4 cycles); the extra ~7 cycles/iter are `$spec_fl` plus an unhoisted `ref.cast (ref $LuaClosure)` on `A`'s upvalue box.
- **`repeat ... until` gap:** `SpecLoop` in `src/codegen/stmt.c` handles `for` and `while`, not `repeat`. `fannkuch`'s hot flip/reverse loops stay on maybe-typed cells (118.5M checked ops on `q1` and `qq`).
- **`particles` leaks:** `bench/particles.lua:46-47` (`local x, y = ...; if y > 600`) triggers 11.4M checked ops (and `life[id] = l` emits a tag branch + `box_num`); `table.sort` at line 61 takes ~13% of total CPU time (`lua_index` + `call_mm1` + `partition` + `lua_tabset`) and drives most of the 33 GC events.
- **Lua 5.5 int-vs-float subtype tax:** `entities` (22.5% of all counted slow ops) and `oo` lose typed arithmetic on `Vec.x`/`Vec.y` and `scale(k)` because one constructor/call passes integer `0` or `1` while everything else is float. LuaJIT (Lua 5.1) pays none of this because all numbers are `double`.
- **Fat layout structs:** Every `$LuaLayout` inherits all 9 fields of `$LuaTable` plus `$desc` (`runtime/prelude/types.wat`), making a 2-field `Vec {x, y}` ~72–88 bytes in V8's heap.
- **Hash tables & strings:** Dictionary lookups chase `$LuaTable -> $Shape -> $idx -> $keys -> $vals` (3–4 cache lines + `anyref` write barriers). WasmGC has no `i64`/`v128` loads from `(array i8)`, so string hashing and equality run 1 byte at a time, and each string is 2 GC objects.

---

## Architectural Boundaries & Ceiling

### Where WasmGC + Turboshaft can match or beat LuaJIT (~0.4–1.3×)
- **Numeric loops over typed arrays and records** (`nbody`, `nbody_arr`, `spectralnorm`, `particles`, `fannkuch`): Turboshaft emits native x86-64/ARM64 machine code comparable to LuaJIT once array accesses are single `array.get`s with hoisted checks and loops aren't starved of inlining budget.
- **OO / vector math** (`oo`, `entities`, `vectors`): AOT inlining + scalar replacement (allocation sinking) + int-to-float observability promotion remove both the GC pressure and the subtype tag checks.
- **Trace-hostile / branchy / recursive code** (`binarytrees`, `vectors`, `closures`, `tilemap` A*): AOT has no trace-abort cliffs; we already beat LuaJIT on 3 of these.

### Where WasmGC has a real structural tax vs LuaJIT
1. **No interior pointers / flat struct arrays / wide loads on `(array i8)`:** Hurts cache locality on large dictionary tables (`hashtab`) and forces byte-at-a-time string hashing/compares (`strings`).
2. **No SIMD on WasmGC arrays:** `v128` SIMD only operates on linear memory.
3. **No weak references:** Prevents full string interning; forces V8's general generational GC and `anyref` write barriers.
4. **No runtime deoptimization for open-world / polymorphic code:** Dynamic sites the static analysis can't prove (e.g. `enemies[i]:update` sharing one base constructor, or non-closed programs) stay indirect unless fed profile data.
5. **Short-run warm-up (< 50 ms):** V8's Liftoff -> TurboFan tier-up adds fixed ms on tiny runs like `strings` and `hashtab`.

### Role of linear memory & PGO
- **Do NOT use linear memory for general NaN-boxing of mixed Lua values** (already rejected in Note 26: GC refs cannot live in linear memory without handle tables, and WasmGC structs already give raw `f64`/`i64` at 0.56 ns/iter).
- **Use linear memory selectively (only if WasmGC-only steps leave a gap and A/B proves a win):**
  - Flat open-addressed / coalesced dictionary slabs (`hashtab`).
  - A linear-memory string byte arena enabling `i64.load` 8-byte hashing/equality and `v128` SIMD pattern/char scans (`strings`).
- **Profile-Guided Optimization (PGO) as an AOT superpower:** `--count` already instruments sites and feeds counts back into compilation. Extending `.counts` to record observed receiver layouts, callees, and number kinds allows monomorphic speculative fast paths even in polymorphic or open-world code — bridging the one genuine capability gap between AOT and a tracing JIT.

---

## High-Level Plan

```mermaid
flowchart LR
  S1["Stage 1<br/>Outline Cold Loops<br/>& Inline Layout Access"] --> S2["Stage 2<br/>Typed Arrays &<br/>Loop Guard Hoisting"]
  S1 --> S3["Stage 3<br/>Int-to-Float Promotion<br/>& Stdlib Specialization"]
  S2 --> S4["Stage 4<br/>AOT Inlining &<br/>Scalar Replacement"]
  S3 --> S4
  S4 --> S5["Stage 5<br/>Typed Maps &<br/>Slim Layouts"]
  S5 --> S6["Stage 6 (Optional)<br/>Hybrid Linear Memory<br/>& PGO"]
```

### Stage 1 — Unblock V8 Inlining & Eliminate Redundant Layout Overhead *(Done: `5fcec67`, `26a9fbb`, `53b6906`)*
**Effort:** S–M · **Targets:** `nbody`, `nbody_arr`, `spectralnorm`, `particles`, `oo`, `tilemap`

Landed:
1. **Outline cold generic loop fallbacks (`5fcec67`):** `emit_outlined_fallback` in `src/codegen/outline.c` moves the generic copy of versioned loops into a sibling `$fv_N` function, shrinking `nbody`'s `$user_0_da1` from 7,283 to 1,345 bytes so V8 inlines every layout accessor.
2. **Inline speculated array probes & gate `--spec-fail` (`5fcec67`):** `emit_spec_probe` in `src/codegen/stmt.c` emits the `$spec_fl`/`$spec_f`/`$spec_i` fast path inline (immune to V8's `1.1×` budget cliff on large functions like `nbody_arr` and `particles`) and omits `$spec_inject` unless `--spec-fail` is enabled.
3. **Reuse once-made closures on direct calls (`26a9fbb`):** Extended `raw_lookup` / `closure_known` from method calls to variable and raw table calls (`A(i, j)`, `Vec.new(...)`, `v3(...)`, `Entity.update(...)`), dropping `$lua_index_ic` and upvalue box `ref.cast`s.
4. **Skip `$lnum` counter & kind writes on steady-state float stores (`53b6906`):** `LACC_WRITE_F` on `LK_NUM` fields now updates `$lnum` and `$k` only on the rare int->float transition.

**Stage 1 results** (`RUNS=3 scripts/bench.sh`, wall clock, vs baseline `53836a8`):
- `nbody`: **0.062 -> 0.030s** (**0.77× of LuaJIT's 0.039s** — now beating LuaJIT on 4/13 benchmarks)
- `spectralnorm`: **0.104 -> 0.085s** (-18%)
- `particles`: **0.340 -> 0.307s** (-10%)
- `tilemap`: **0.163 -> 0.149s** (1.16× of LuaJIT)
- `oo`: **0.100 -> 0.093s** (1.29× of LuaJIT)
- `nbody_arr`: **0.119 -> 0.112s** (-6%)
- `ctest`: 622/622 green (default, `-O0`, `--loop-chunk=1`, `--check-proofs`, `--spec-fail`, `test_freestanding`).

---

### Stage 2 — Typed Dense Array Parts & Loop-Invariant Guard Hoisting *(Done: `b68a18b`, `e31cba1`, `9d065d3`, `b331562`, `1483751`)*
**Effort:** L (Design Note 27: `docs/design/27-typed-arrays.md`) · **Targets:** `nbody_arr`, `spectralnorm`, `particles`, `fannkuch`

Landed:
1. **Restartable versioning of `repeat ... until` loops (`e31cba1`):** Extended `SpecLoop` / `emit_float_version` to `STMT_REPEAT`, unlocking typed integer array operations in `fannkuch`'s flip and swap loops (`spec_repeat` diff fixture).
2. **Dense `AK_FLOAT` and `AK_INT` array parts with one-way demotion (`9d065d3`):** Added `$I64Arr`, `$akind`, and `$iarr` to `$LuaTable`/`$LuaLayout`, dense birth in `$tab_new_farr`/`$tab_new_iarr`/`$arr_append`/`$tab_set_arr_{f,i}`, inline dense reads/writes in `arrays.c`/`stmt.c`, and one-way demotion on mixed/hole writes (`dense_arrays` diff fixture).
3. **Unobservable exact int-to-float promotion for numeric arrays (`b331562`):** Added `inexact` (`|v| > 2^53`) tracking and conservative backward subtype-observability analysis (`compute_array_promotes`) in `layout.c`, promoting exact integer constants into `AK_FLOAT` (with `--check-proofs` exact-f64 checks and `array_promote_sound` soundness fixture).
4. **Loop-invariant and per-iteration dense-array backing & bounds hoisting (`1483751`):** Hoisted `$farr`/`$iarr` + `$alen` (with counter-bounds checks, constant-key bounds checks, dynamic-store `$hal = 0` invalidation, runtime `$tab_try_promote_f`, and `--check-proofs` `$pc_hoist_{f,i}` checks; `hoist_array_bounds` diff fixture).

**Stage 2 results** (`RUNS=3 scripts/bench.sh`, wall clock, vs baseline `53836a8` and Stage 1 `78d11ef`):
- `fannkuch`: **0.336 -> 0.203s** (-40% — **0.97× of LuaJIT's 0.210s**, now beating LuaJIT on **5/13** benchmarks!)
- `spectralnorm`: **0.104 -> 0.085 -> 0.048s** (-54% vs baseline, -44% vs Stage 1; 1.37× of LuaJIT)
- `nbody_arr`: **0.119 -> 0.112 -> 0.071s** (-40% vs baseline, -37% vs Stage 1; 2.09× of LuaJIT)
- `particles`: **0.340 -> 0.307 -> 0.242s** (-29% vs baseline, -21% vs Stage 1; 2.35× of LuaJIT)
- `nbody`: **0.033s** (0.87× of LuaJIT), `vectors`: **0.201s** (0.38×), `binarytrees`: **0.088s** (0.52×), `closures`: **0.046s** (0.90×), `tilemap`: **0.148s** (1.19×), `oo`: **0.099s** (1.41×), `entities`: **0.158s** (2.00×), `strings`: **0.060s** (1.67×), `hashtab`: **0.075s** (2.34×).
- `ctest`: 622/622 green (default, `-O0`, `--loop-chunk=1`, `--check-proofs`, `--spec-fail`, `test_freestanding`).
- Note: `particles.lua:47` (`if y > 600 then y = 600`) remains a local/field int-to-float promotion target for Stage 3.

---

### Stage 3 — Function Specialization, Layout Float Fast Paths & Stdlib Lowering *(Done: `4267e48`, `2b46bac`, `50c8084`, `88636ac`, `bc8e67e`, `6af15de`)*
**Effort:** M–L (Design Note 28: `docs/design/28-stage3-specialize.md`) · **Targets:** `oo`, `entities`, `particles`, `strings`

Landed:
1. **Per-parameter layout float fast path for small functions (`2b46bac`):** `layout_float_func` (`layout.c`) + `emit_float_func` (`stmt.c`) check per-parameter `(ref.test $Lay<l>)` + `$k<s>` kind bits (immune to GC'd integer-initialized instances whose global `$lnum` never decrements) plus global `$lnum` for non-parameter reads, emitting raw `f64` fast paths for `Vec:add`, `Vec:scale`, `Vec:len2`, `Vec.__sub`, `Vec.__mul`, `Vec:len`, `Vec:normalized` (`float_func_lnum` diff fixture).
2. **Specialized `table.sort(t, cmp)` for statically known comparators (`50c8084`):** Added `layout_fn_readonly` (`layout.c`), `table.sort` comparator site inference (`analysis.c`), and monomorphized `$tsort_i_<fid>` (in-place `$I64Arr` quicksort) and `$tsort_a_<fid>` (generic table with direct `$user_<fid>_da1` calls) in `expr.c`/`module.c`, cutting `particles` sort time from 66.8ms to 35.9ms (nearly 2× faster than LuaJIT's 63.6ms; `table_sort_spec` diff fixture).
3. **String method direct lowering & compiled constant `string.format` (`88636ac`):** Typed `BLT_LIB_STRING` returns in `layout.c`, lowered 1–2 arg `string.byte` / `s:byte` straight to `$str_byte_1_val` / `$str_byte_1_cell` (`strings` `byte_loop` 11.0ms -> 2.9ms), batched `$fmt_fixed` and `$fmt_int` buffer writes behind a single `$builder_reserve`, and compiled constant `string.format` calls to dedicated `$sfmt_<id>` helpers with unboxed `i64`/`f64` arguments (`strings` `string.format` 42.8ms -> 20.7ms; `string_fast_spec` diff fixture).
4. **Short-circuit boolean conditions, inline mixed-array float/i31 paths, and `--explain` fix (`bc8e67e`):** Lowered `and`/`or`/`not` directly to `i32` control flow in `emit_truthy`, inlined `i31` reads in `emit_spec_read` and non-`$FMark` float overwrites in `emit_ix_set_f`, and fixed `explain.c` to report `mixed-number` instead of `unknown` for `fview`-dropped locals (`particles.lua:47`).
5. **Numeric direct-entry cloning (`6af15de`):** For small non-vararg functions with mixed numeric parameters across direct call / metamethod sites (`frand`, `Vec:scale`, `Vec.__mul`), infer up to `CLONE_MAX = 4` concrete `(i64|f64|anyref)` clones (`$user_<f>_c<k>` / `_c<k>_1`) with per-clone return type inference (`frand` returns raw `f64` across all call sites, unlocking direct `$host_math` for `math.cos`/`sin` in `particles`; `direct_clone_num` diff fixture).

**Stage 3 full benchmark results** (`RUNS=3 scripts/bench.sh`, wall clock, vs baseline `53836a8` and Stage 2 `30dc070`):

| bench | lua5.5 | luajit | baseline | Stage 2 | **Stage 3 (wall)** | **wall / luajit** |
|---|---:|---:|---:|---:|---:|---:|
| `vectors` | 1.085 | 0.525 | 0.206 | 0.201 | **0.187** | **0.36×** |
| `binarytrees` | 0.353 | 0.173 | 0.091 | 0.088 | **0.092** | **0.53×** |
| `nbody` | 0.443 | 0.038 | 0.062 | 0.033 | **0.033** | **0.87×** |
| `fannkuch` | 0.822 | 0.210 | 0.333 | 0.203 | **0.202** | **0.96×** |
| `closures` | 0.076 | 0.052 | 0.040 | 0.046 | **0.050** | **0.96×** |
| `oo` | 0.454 | 0.071 | 0.100 | 0.099 | **0.080** *(0.076 on 5-run)* | **1.13×** |
| `tilemap` | 0.286 | 0.127 | 0.163 | 0.148 | **0.147** | **1.16×** |
| `strings` | 0.066 | 0.036 | 0.062 | 0.060 | **0.048** *(0.042 on 5-run)* | **1.33×** |
| `spectralnorm` | 0.945 | 0.033 | 0.104 | 0.048 | **0.050** | **1.52×** |
| `entities` | 0.678 | 0.075 | 0.157 | 0.158 | **0.129** | **1.72×** |
| `nbody_arr` | 0.388 | 0.035 | 0.119 | 0.071 | **0.070** | **2.00×** |
| `particles` | 0.590 | 0.105 | 0.340 | 0.242 | **0.212** | **2.02×** |
| `hashtab` | 0.101 | 0.030 | 0.075 | 0.075 | **0.077** | **2.57×** |

- `ctest`: 622/622 green (default, `-O0`, `--loop-chunk=1`, `--check-proofs`, `--spec-fail`, `test_freestanding`).
- **5/13 benchmarks beat LuaJIT**; **8/13 are at or under ~1.3× LuaJIT**; remaining primary gaps are GC allocation of short-lived `Vec` temporaries (`entities`, `oo`, `vectors` -> Stage 4) and hash-table lookups (`hashtab`, `tilemap`, `strings` `freq` -> Stage 5).

---

### Stage 4 — AOT Inlining, Scalar Replacement & Slim Sealed Layouts *(Done: `f9701b3`, `ad3150e`, `19b3544`)*
**Effort:** L (Design Note 29: `docs/design/29-stage4-sroa.md`) · **Targets:** `entities`, `oo`, `vectors`

Landed:
1. **AOT AST inlining + intra-procedural SROA (`ad3150e`):** Added `src/codegen/inline.c` cloning `ParseResult` into a private `NodePool` and running up to 3 bottom-up rounds of targeted AST inlining (layout constructors, methods, super-methods, arithmetic metamethods, preserving exact left-to-right evaluation order, short-circuit `and`/`or`, and nil-receiver errors), subclass dead-metatable & field-init merging (`fold_subclass_meta` giving `Enemy` and `Bullet` distinct layouts with raw `f64` `cooldown`/`ttl` and eliminating dead base `vec(0, 0)`), and intra-procedural scalar replacement (`ast_sroa_pass` eliminating non-escaping temporaries, reassigned loop accumulators, and definite-init `if`/`else` records).
2. **Per-object float fast paths & recursive `raw_lookup` (`ad3150e`):** Extended `raw_lookup` to multi-level `__index` inheritance (inlining `b:aabb(e)` into `entities`'s collision loop), extended `layout_float_func` / `emit_float_func` with 1-hop parameter field checks (`self.pos`, `self.vel`, `player.pos`), layout-safe callee auditing (`frand`, `self.timer`), and `$user_N_f` cold delegation (keeping `$user_12_da1` compact), added per-iteration speculated `LK_NUM` field checks in `SpecLoop` (freeing `oo` and `entities` loops from polluted global `$lnum` counters), and propagated numeric uses in `compute_maybe_slots` across layout constructors and local copies (`inline_sroa_spec` diff fixture, `/codegen/inline_sroa`).
3. **Slim sealed `$LuaRecord` layouts (`19b3544`):** Added 0-field `(type $LuaRecord (sub (struct)))` in `runtime/prelude/types.wat` (recognized as `"table"` in `$basic_type_bytes`/`$basic_type_name`/`$type_is`), whole-program sealing audit (`compute_sealed_layouts` in `layout.c`, keeping metatables and `__index`/`__newindex` targets unsealed), slim payload-only `$Lay<l>` structs without `$LuaTable` header, `$TArr` of `$LMark`, `$g_next_table_id`, or `$setmeta_new` (`slim_record_spec` diff fixture, `/codegen/slim_sealed_record`).

**Stage 4 full benchmark results** (`RUNS=3 scripts/bench.sh`, wall clock, vs baseline `53836a8` and Stage 3 `b040f1e`):

| bench | lua5.5 | luajit | baseline | Stage 3 | **Stage 4 (wall)** | **wall / luajit** |
|---|---:|---:|---:|---:|---:|---:|
| `vectors` | 1.072 | 0.519 | 0.206 | 0.187 | **0.039** | **0.08×** |
| `oo` | 0.453 | 0.070 | 0.100 | 0.080 | **0.026** | **0.37×** |
| `binarytrees` | 0.358 | 0.169 | 0.091 | 0.092 | **0.092** | **0.54×** |
| `entities` | 0.685 | 0.078 | 0.157 | 0.129 | **0.052** | **0.67×** |
| `nbody` | 0.433 | 0.038 | 0.062 | 0.033 | **0.034** | **0.89×** |
| `closures` | 0.076 | 0.051 | 0.040 | 0.050 | **0.047** | **0.92×** |
| `fannkuch` | 0.826 | 0.209 | 0.333 | 0.202 | **0.203** | **0.97×** |
| `tilemap` | 0.289 | 0.124 | 0.163 | 0.147 | **0.141** | **1.14×** |
| `strings` | 0.066 | 0.037 | 0.062 | 0.048 | **0.046** | **1.24×** |
| `spectralnorm` | 0.940 | 0.033 | 0.104 | 0.050 | **0.050** | **1.52×** |
| `particles` | 0.599 | 0.102 | 0.340 | 0.212 | **0.210** | **2.06×** |
| `nbody_arr` | 0.383 | 0.034 | 0.119 | 0.070 | **0.071** | **2.09×** |
| `hashtab` | 0.101 | 0.030 | 0.075 | 0.077 | **0.073** | **2.43×** |

- GC events (`--trace-gc`): `entities` **115 -> 33** (-71%), `vectors` **75 -> 30** (-60%), `oo` **69 -> 41** (-41%).
- `ctest`: 622/622 green (default, `-O0`, `--loop-chunk=1`, `--check-proofs`, `--spec-fail`, `test_freestanding`, `test_count`, `test_explain`, `test_layouts`).
- **7/13 benchmarks now beat LuaJIT** (median `wall / luajit` = **0.97×**); **9/13 are at or under ~1.25× LuaJIT**; remaining primary targets are hash-table lookups (`hashtab`, `tilemap`, `strings` -> Stage 5) and dense numeric array/struct inner loops (`particles`, `nbody_arr`, `spectralnorm`).

---

### Stage 5 — Specialized Primitive-Keyed Hash Tables (WasmGC) *(Done: `010d9f0`, `74d7849`)*
**Effort:** M–L (Design Note 30: `docs/design/30-stage5-typed-maps.md`) · **Targets:** `hashtab`, `tilemap`, `strings`

Landed:
1. **Zero-bloat `$Shape`-subtype storage (`$own = 2 / 3`, `74d7849`):** Opened `$Shape` as `(sub (struct ...))` and stored `$IMap` (`$own = 2`) and `$SMap` (`$own = 3`) directly in `$LuaTable.$shape` with `$Shape.$n = 0, $mask = 0, $idx = [0]` (0 extra fields on `$LuaTable`/`$LuaLayout`, never cached by `$IC`/`$XIC`/`$MIC`, avoiding the `+11.4 ms` `flood` / `+3.6 ms` `obj_ins` allocation regressions seen when adding fields to `$LuaTable`).
2. **Compact 32-bit-first `$IMap` (`runtime/prelude/maps.wat`):** Flat open-addressed integer-keyed map starting with `$k32 : $IArr` + `VK_I32` (`$i32vals : $IArr`) and widening in place (`$imap_widen_keys`, `$imap_i32_to_i64`) while preserving exact `lowbias32` hash/slot invariance. Zero pointer arrays in primitive value kinds (zero write barriers, ~0.03 ms V8 Scavenge at 524,288 slots), 75% load factor, one-way demotion on mismatched non-nil key writes, and full `#t` / `$arr_append` / `$tab_demote` / `next` tombstone compatibility. Cut `hashtab`'s sparse-int phase (`int_ins + int_get + int_del + pairs`) from **44.7 ms -> 35.7 ms** (-20%).
3. **Dense compact `$SMap` (`runtime/prelude/maps.wat`):** Python-3.6-style compact string-keyed map combining a primitive `$sidx : $IArr` index table (0=empty, bit 31=live + 6-bit hash tag + `pos+1`, `>0`=tombstone preserving `next` resumption) with dense `$mkeys : $StrCache` and typed value arrays (`VK_I32`/`VK_I64`/`VK_FLOAT`/`VK_TRUE`/`VK_ANY`) grown via bulk `array.copy`. Rehashing without deletions writes zero pointers (cutting `hashtab` `str_ins` Scavenge pauses from 7.5 ms to 1.8 ms). Static empty-dict hint (`layout_is_smap_ctor` -> `$tab_new_smap`) skips 32 `$shape_child` allocations in `tilemap` A* (`astar` 101.1 ms -> ~91–93 ms); runtime promotion handles tables crossing 32 string keys (`$smap_promote_from_shape`).
4. **Inlined unboxed codegen access paths (`index.wat`, `expr.c`, `maybe.c`, `stmt.c`):** Added leaf-inlined `$lua_index_ik_truthy`, `$lua_index_truthy`, `$lua_tabset_ik_nil`, `$lua_index_cell`, and `$lua_tabset_{i,f}` to eliminate boxing and reduce Liftoff tier-up call depth (`typed_map_spec` diff fixture, `/codegen/typed_maps`).

**Stage 5 full benchmark results** (`RUNS=3 scripts/bench.sh`, wall clock, vs baseline `53836a8` and Stage 4 `c9cfa6b`):

| bench | lua5.5 | luajit | baseline | Stage 4 | **Stage 5 (wall)** | **wall / luajit** |
|---|---:|---:|---:|---:|---:|---:|
| `vectors` | 1.079 | 0.523 | 0.206 | 0.039 | **0.038** | **0.07×** |
| `oo` | 0.458 | 0.072 | 0.100 | 0.026 | **0.027** | **0.38×** |
| `binarytrees` | 0.358 | 0.172 | 0.091 | 0.092 | **0.097** | **0.56×** |
| `entities` | 0.678 | 0.076 | 0.157 | 0.052 | **0.056** | **0.74×** |
| `nbody` | 0.441 | 0.038 | 0.062 | 0.034 | **0.035** | **0.92×** |
| `fannkuch` | 0.822 | 0.210 | 0.333 | 0.203 | **0.204** | **0.97×** |
| `closures` | 0.075 | 0.050 | 0.040 | 0.047 | **0.053** | **1.06×** |
| `tilemap` | 0.293 | 0.128 | 0.163 | 0.141 *(0.149)* | **0.137–0.141** | **1.10×** |
| `strings` | 0.067 | 0.037 | 0.062 | 0.046 | **0.044** | **1.19×** |
| `spectralnorm` | 0.945 | 0.033 | 0.104 | 0.050 | **0.049** | **1.48×** |
| `particles` | 0.591 | 0.103 | 0.340 | 0.210 | **0.207** | **2.01×** |
| `nbody_arr` | 0.385 | 0.035 | 0.119 | 0.071 | **0.072** | **2.06×** |
| `hashtab`\* | 0.100 | 0.029\* | 0.075 | 0.073 *(0.077)* | **0.067–0.069** | **2.38×\*** |

- \* **Important `hashtab` caveat vs LuaJIT:** LuaJIT is Lua 5.1 (53-bit IEEE-754 doubles, no 64-bit ints). In `bench/hashtab.lua`, `(seed * 1103515245 + 12345) % 2147483648` loses precision above 53 bits in LuaJIT and collapses into a tiny cycle (`luajit` prints `600000 685` — ~685 live keys, 100% L1-resident), whereas `lua5.5` and `lua2wasm` compute exact 64-bit Lua 5.5 integers (`154954 192149` — 259,182 distinct keys across 524,288 DRAM slots). Against `lua5.5` doing the same exact workload, Stage 5 `lua2wasm` runs at **0.69× wall clock** (**1.45× faster** than `lua5.5`).
- `ctest`: 622/622 green (default, `-O0`, `--loop-chunk=1`, `--check-proofs`, `--spec-fail`, `test_freestanding`, `test_count`, `test_explain`, `test_layouts`, `test_codegen`).
- **9/13 benchmarks are now at or under ~1.2× LuaJIT** (6–7 beating LuaJIT outright, median `wall / luajit` = **1.06×**). Remaining pure-WasmGC opportunities before Stage 6: `tilemap`'s fallback loops (`$fv_11` in `flood` and `$fv_9` in `heap_pop`) and dense numeric loop overhead on `particles`, `nbody_arr`, and `spectralnorm`.

---

### Stage 5.5 — WasmGC Polish *(Done)*
**Targets:** `tilemap`, `nbody_arr`, `nbody`, `spectralnorm`, `particles`

Landed:
1. **Non-final multivalue direct calls (`expr.c`, `inline.c`, `explain.c`):** Restricted `is_multival_tail` rejection in `direct_call_target`, `inline_target`, and `--explain` to only the *last* argument (`na > first && is_multival_tail(call_arg(e, na - 1))`). Previously, calls like `flood(1 + rnd() % W, math.floor(H / 2), i)` in `tilemap` (and `drive(Vec.new(...), 20000)` in `counted.lua`) were forced indirect because a non-final argument was a call, poisoning `tilemap`'s `flood` stack into `$fv_11` (16.4%).
2. **Lenient `LK_NUM` layout field reads (`stmt.c`):** Allowed speculated `LK_NUM` reads in comparisons and float-producing arithmetic to accept exact integers (`|v| <= 2^53`) via `f64.convert_i64_s`, eliminating `$fv_9` fallbacks in `tilemap`'s `heap_pop` (6.5%). Together with (1), `tilemap` dropped `0.141s -> 0.112s` (**0.88× LuaJIT**, beating LuaJIT by 12%).
3. **Pure-leaf AOT inlining & read-only `dense == 3` counter hoisting (`inline.c`, `stmt.c`, `layout.c`, `explain.c`):** Inlined tiny pure leaf functions (`!has_table && !has_call && stmts <= 4 && ret_shape == RET_SINGLE && n_upvalues == 0`, e.g., `A(i, j)` in `spectralnorm`), enabled read-only counter-indexed `dense == 3` array hoisting, and skipped dead fully-inlined closures in `--explain` (`layout_fn_reachable`). `spectralnorm` dropped `0.049s -> 0.042s`.
4. **Unboxed `i31` fast paths & `AK_MIXED` array hoisting (`index.wat`, `analysis.c`, `layout.c`, `stmt.c`, `proofs.c`):** Added `i31` key fast paths to `$lua_tabset_{i,f}` and `$lua_index_cell` (eliminating ~5.1M `$LuaFloat` allocations in `particles`'s `emit` and `table.sort`), unboxed numeric array comparisons in `expr_numeric_evidence` (`py[a] < py[b]`), and hoisted `AK_MIXED` float-mixed (`akind 3`: `$hta + $hfa`, e.g., `px`/`py`) and int-mixed (`akind 4`: `$hta` for `has_nil_store` tables like `alive`) arrays with `--check-proofs` checks (`$pc_hoist_mf`/`$pc_hoist_mi`). `particles` dropped `0.207s -> 0.172s`.
5. **Nested float versions & read-only `$TArr` hoisting (`stmt.c`, `expr.c`, `outline.c`, `internal.h`):** Enabled nested `emit_float_version` inside `STMT_FOR_NUM` loops (`for_depth > fv_for_depth`) with inherited hoist slots, nested-loop aliasing safety (`$hal = 0` invalidation on non-hoisted/OOB/fallback paths), and non-failing read-only `$TArr` (`akind 5`) hoisting for table-of-tables loops (`bodies[i]` / `bodies[j]`). `nbody_arr` dropped `0.072s -> 0.045s` (**-37.5%**) and `nbody` dropped `0.035s -> 0.031s` (**0.82× LuaJIT**).

**WasmGC Polish full benchmark results** (`RUNS=3 scripts/bench.sh`, wall clock, vs baseline `53836a8` and Stage 5 `74d7849`):

| bench | lua5.5 | luajit | baseline | Stage 5 | **Polish (wall)** | **wall / luajit** |
|---|---:|---:|---:|---:|---:|---:|
| `vectors` | 1.087 | 0.520 | 0.206 | 0.038 | **0.036** | **0.07×** |
| `oo` | 0.459 | 0.071 | 0.100 | 0.027 | **0.027** | **0.38×** |
| `binarytrees` | 0.357 | 0.170 | 0.091 | 0.097 | **0.097** | **0.57×** |
| `entities` | 0.687 | 0.077 | 0.157 | 0.056 | **0.055** | **0.71×** |
| `nbody` | 0.435 | 0.038 | 0.062 | 0.035 | **0.031** | **0.82×** |
| `tilemap` | 0.290 | 0.127 | 0.163 | 0.137–0.141 | **0.112** | **0.88×** |
| `fannkuch` | 0.830 | 0.213 | 0.333 | 0.204 | **0.207** | **0.97×** |
| `closures` | 0.077 | 0.050 | 0.040 | 0.053 | **0.053** | **1.06×** |
| `strings` | 0.066 | 0.036 | 0.062 | 0.044 | **0.042** | **1.17×** |
| `spectralnorm` | 0.941 | 0.033 | 0.104 | 0.049 | **0.042** | **1.27×** |
| `nbody_arr` | 0.385 | 0.035 | 0.119 | 0.072 | **0.045** | **1.29×** |
| `particles` | 0.596 | 0.104 | 0.340 | 0.207 | **0.172** | **1.65×** |
| `hashtab`\* | 0.101 | 0.031\* | 0.075 | 0.067–0.069 | **0.070** | **2.26×\*** |

- `ctest`: 622/622 green (including `wasmgc_polish_spec` across default, `-O0`, `--loop-chunk=1`, `--check-proofs`, and `--spec-fail=1`).
- **7/13 benchmarks now beat LuaJIT outright** (median `wall / luajit` = **0.97×**); **11/13 are under 1.3× LuaJIT**.

---

### Stage 6 (Optional, Measurement-Gated) — Selective Linear Memory & PGO
Only pursue if Stages 1–5 leave meaningful gaps against LuaJIT on specific workloads:

1. **Linear-memory dictionary slabs & string byte arena:**
   - Flat interleaved `(key, val, hash)` hash nodes in linear memory (1 cache line per probe) for large dictionaries (`hashtab`).
   - Linear-memory byte arena for strings enabling `i64.load` 8-byte-at-a-time hashing/comparison and `v128` SIMD scanning (`strings`).
   - Requires a clean lifetime/reclamation scheme (e.g., bump + mark/compact or reference-free arena reset) without regressing WasmGC simplicity elsewhere.
2. **Profile-Guided Optimization (PGO) over `--count`:**
   - Extend `--count` to record observed types, polymorphic call targets (e.g., `enemies[i]:update`'s class distribution), and hot branches into `<prog>.counts`.
   - Use `--pgo=<file>` to emit guarded monomorphic fast paths for polymorphic and open-world call sites that closed-world static analysis cannot prove.

---

## Summary Roadmap & Target Trajectory

| Stage | Core Lever | Primary Benchmarks Moved | Expected `wall / luajit` |
|---|---|---|---|
| **Baseline** | Note 26 phases 0, 1, 3 + restartable loops | — | 0.39× – 3.50× (median ~1.6×) |
| **Stage 1** | Outline cold fallbacks, cast-once layout access | `nbody`, `nbody_arr`, `particles` | `nbody` ~1.1× |
| **Stage 2** | Typed dense array parts + hoisted bounds + `repeat` | `nbody_arr`, `spectralnorm`, `particles`, `fannkuch` | array benches ~1.1–1.4× |
| **Stage 3** | Int-to-float promotion + `sort`/`format`/pattern spec | `oo`, `entities`, `particles`, `strings` | `oo` ~1.0–1.1×, `particles` ~1.2× |
| **Stage 4** | AOT inlining + scalar replacement + slim layouts | `entities`, `oo`, `vectors` | `entities` ~1.0–1.2×, `oo` ≤ 1.0× |
| **Stage 5** | Specialized WasmGC primitive hash maps | `hashtab`, `tilemap`, `strings` | `hashtab` ~1.4–1.6×, `tilemap` ~1.0× |
| **Stage 6** | Selective linear memory (SIMD/slabs) + PGO | `hashtab`, `strings`, open-world Lua | ~1.0× across the suite |

## Guardrails (apply to every stage)

- **Wall-clock A/B against the previous commit** (`RUNS=5 scripts/bench.sh`, alternating runs) before keeping a change; check `INLINING=` traces whenever a function grows.
- **All four test modes stay green:** default, `-O0`, `--loop-chunk=1`, `--check-proofs`, plus `--spec-fail` and `test_freestanding`.
- **Clean-room discipline:** Design from Lua 5.5 manual semantics and public compiler techniques; never read reference Lua or LuaJIT C source.
- **Design doc before high-blast-radius changes:** Stages 2, 4, and 6 each get a short `docs/design/<n>-*.md` locking in invariants and edge-case fixtures before coding.
