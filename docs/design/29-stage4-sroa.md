# Design Note 29: Stage 4 — AOT Inlining, Scalar Replacement (SROA), and Slim Sealed Layouts

## Motivation

Stage 3 brought 5/13 benchmarks ahead of LuaJIT and 8/13 within ~1.3× wall clock (`oo` 0.076–0.080s, `tilemap` 0.147s, `strings` 0.042–0.048s). Profiling the remaining OO / vector-heavy benchmarks (`entities` 0.129s vs LuaJIT 0.075s; `oo` 0.080s vs 0.071s; `vectors` 0.187s vs 0.525s) exposes three root causes that V8's Turboshaft backend cannot fix on its own:

1. **Allocation-site merging on subclass constructors (`entities`):**
   `Enemy.new` and `Bullet.new` call `Entity.new(x, y)` and then `setmetatable(e, Enemy)` / `setmetatable(b, Bullet)`. Because all three share site 26:
   - `enemies[i]:update(dt, player)` and `bullets[i]:update(dt)` stay polymorphic (`function(29,49,75)`) and go through indirect `$lua_method_ic` + `$lua_call1` (boxing `dt` 1.2M times/run).
   - Subclass fields (`Enemy.cooldown`, `Bullet.ttl`) fall out of the layout into the hash part.
2. **Short-lived layout-table temporaries (111 GC events in `entities`, 78 in `vectors`, 70 in `oo`):**
   V8 Turboshaft does not perform escape analysis / allocation sinking on WasmGC `struct.new`. Every `(player.pos - self.pos):len()`, `self.vel * dt`, and Rodrigues vector expression allocates 80-byte `$Lay0` structs only to read `.x`/`.y`/`.z` once and discard them (12 of 13 `v3` allocations per iteration in `vectors.lua` never escape).
3. **Fat `$LuaLayout` base struct (`oo`, `entities`, `vectors`):**
   Every `$Lay<l>` inherits all 11 fields of `$LuaTable` plus `$desc` (12 base fields ≈ 56 bytes of dead overhead for a 2-field `Vec {x, y}`), inflating heap churn and GC scavenge frequency even for escaping `Vec` objects (`self.pos = ...` in `oo.lua`).

---

## Design

### Step 4.1: Targeted AST-Level AOT Inlining (`src/codegen/inline.c`)

Run an AST-to-AST inlining pass **after** Round 1 `layout_analyze` (so direct call, method call, and metamethod targets are known, and `--dump-layouts` still reflects source sites) and **before** Round 2 `layout_analyze` + `infer_signatures`. Never runs at `-O0`.

**Eligibility (callee `K`):**
- Non-vararg, non-recursive (enforced by call-graph check / depth limit), small (`<= 12` statements), no nested function definitions (`EXPR_FUNCTION` / `STMT_LOCAL_FUNC`), no `error`/`assert`/`pcall`/`xpcall`/`debug`/`load`/`require`, no `goto` labels, no `<close>` attributes.
- Every upvalue of `K` originates in an ancestor scope reachable from the caller (adding an `UpvalueRef` along the parent chain when needed, preserving exact shared-box identity).
- Call site is statically pinned and guaranteed non-nil (`bound_target`, `layout_call_target` with `!maybe_nil && raw && clo_once[K]`, or `layout_metamethod` with `!nilable && clo_once[K]`).
- **Surgical trigger (zero bloat on plain arithmetic functions):** only inline when `K` either:
  1. Allocates a fresh table (`EXPR_TABLE` / `setmetatable({...}, mt)`), OR
  2. Receives or returns a layout table (constructor, vector/record operator, method, or subclass helper like `Entity.new`, `Entity.update`, `Entity:aabb`, `Vec.__add`/`__sub`/`__mul`, `Vec:len`/`len2`/`scale`/`normalized`, `Vec3:dot`/`cross`/`lerp`, `Particle:step`).

**Lowering (exact Lua 5.5 semantics):**
- **Statement-context calls (`Entity.update(self, dt)`):** bind arguments left-to-right into fresh caller locals, splice cloned body statements directly (turning `return` into `break` out of a synthetic single-iteration block or result assignment when needed).
- **Expression-context calls (`self.pos + self.vel * dt`, `(player.pos - self.pos):len()`):**
  - Hoist the inlined call's statements immediately before the enclosing statement in its `Block`, preserving exact Lua left-to-right evaluation order by binding any earlier non-pure subexpressions to fresh temporaries first.
  - Never hoist out of the short-circuited RHS of `and`/`or` or loop conditions (where evaluation is conditional).
  - Multi-return / early-return callees (e.g. `Vec:normalized()`) lower cleanly using a single-return result local inside a `do ... end` / `if ... else ... end` block.
- **Multi-pass bottom-up:** up to 3 rounds so chains (`vec` -> `Vec.__sub` / `Vec:normalized` -> `Enemy:update`) flatten cleanly. Each inlined `EXPR_TABLE` is a fresh AST node, giving `Enemy.new` and `Bullet.new` distinct allocation sites in Round 2 `layout_analyze`.

### Step 4.2: Intra-Procedural Scalar Replacement of Non-Escaping Table Locals (`src/codegen/sroa.c`)

Run on the AST right after Step 4.1, **before** Round 2 `layout_analyze`.

**Eligibility for a local variable `v` in a function or `main`:**
1. Not captured by any closure (`!captured[v]`), not a parameter, not `<close>`.
2. **All definitions** (`STMT_LOCAL` and every `STMT_ASSIGN` targeting `v`) are either `{k1 = e1, ..., kn = en}` or frozen `setmetatable({k1 = e1, ..., kn = en}, mt)` with:
   - The exact same non-empty set of `1 <= n <= 8` distinct string keys `{k1, ..., kn}` (no positional entries, no computed keys).
   - Every value `e_i` statically guaranteed non-nil (numeric/bool/string literal, arithmetic/unary op, non-nil builtin, non-nil local) — ensuring reading `v.k_i` could never miss into `mt.__index`.
   - Every `mt` expression side-effect-free and proven to be a table (or `nil`) by Round 1 `layout_analyze` (so omitting `setmetatable` cannot drop a type error; a fresh table has no `__metatable`).
3. **All uses** of `v` in its scope are exclusively:
   - `v.k_i` (read of a key in `{k1, ..., kn}`), or
   - `v.k_i = rhs` (write to a key in `{k1, ..., kn}` where `rhs` is statically non-nil).
   - Never bare `v` (never escapes, never compared with `==`/`~=`, never passed to a call, never stored in a table/upvalue/global, never returned, never `#v`).

**Rewrite:**
- Allocate `n` fresh locals `v__k1 .. v__kn` (not captured, named for `--explain`).
- `local v = setmetatable({k1 = e1, ...}, mt)` → `local v__k1, ..., v__kn = e1, ...`
- `v = setmetatable({k1 = e1, ...}, mt)` → `v__k1, ..., v__kn = e1, ...` (preserving exact simultaneous assignment semantics for loop accumulators like `center = center + moved`).
- `v.k_i` → `v__k_i`, `v.k_i = rhs` → `v__k_i = rhs`.

### Step 4.3: Slim Sealed `$LuaRecord` Layouts (`src/codegen/layout.c`, `runtime/prelude/types.wat`)

For a layout `L` whose sites:
- Never escape, never have dynamic keys (`dyn == 0`), never have array elements (`elems == 0`),
- Are never passed to `pairs`/`next`/`#`/`rawget`/`rawset`/`getmetatable`/`setmetatable`(post-ctor)/`tostring`,
- Are never used as table keys or compared with generic `==`/`~=` (identity-free or pinned `__eq`),

emit `$Lay<l>` as a subtype of a 0-field abstract `(type $LuaRecord (sub (struct)))` instead of `$LuaTable`:
- Contains **only** its declared fields (plus a single packed `$kbits` `i32` if any `LK_NUM` fields exist — eliminating per-field `$k0`/`$k1` fields too).
- `Vec {x, y}` shrinks from **16 fields (~88 bytes)** to **3 fields (32 bytes)** (or **2 fields / 24 bytes** when `LK_FLOAT`) with **zero GC pointer fields** and **zero `$g_next_id` updates**.
- `$type_is` and `$lua_type` recognize `(ref.test (ref $LuaRecord))` as `"table"`.

---

## Implementation Steps (each its own commit + `ctest` + A/B benchmark)

| Step | Scope | Primary targets |
|---|---|---|
| **4.1** | AST-level AOT inlining (subclass constructors + layout-table helpers) | `entities` (monomorphic `:update`, layout `cooldown`/`ttl`), `oo`, `vectors` |
| **4.2** | Intra-procedural scalar replacement (SROA) of non-escaping table locals | `entities` (GC 111 → ~30), `vectors` (GC 78 → ~8), `oo` |
| **4.3** | Slim sealed `$LuaRecord` layouts + packed `$kbits` | `oo` (GC 70 → ~25, ~0.060s), `entities`, `vectors` |
| **4.4** | Full Stage 4 13-benchmark suite + `docs/luajit-plan.md` update | All 13 benchmarks |
