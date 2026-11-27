# 26 — Table layouts: typed WasmGC structs for tables the program builds

Status: accepted (2026-11-27), with the decisions at the end.
- **Phase 0, the analysis:** implemented in `src/codegen/layout.c`, printed
  by `--dump-layouts`, goldens in `tests/layout/` (`test_layouts`).
- **Phase 1, layout structs and typed field access:** implemented, with the
  changes from the plan listed under "Phase 1 as built".
- **Phase 3 and the float versions of loops:** implemented, described under
  "As built: calls, metamethods, float versions".
- **Phase 2 (typed array parts) and phase 4 (scalar replacement):** not
  started. They are open in `docs/perf-backlog.md`.

The analysis's results on the benchmarks are under "Phase 0 findings".

## Problem

`--count` (`scripts/count.sh`) measures what actually runs. On the
benchmarks where lua2wasm is furthest from its potential, almost no
arithmetic that runs is typed, and the values come out of tables:

| bench | ops run typed | calls run direct | constant-key reads | integer-key reads |
|---|---:|---:|---:|---:|
| spectralnorm | 0.0% | 0.0% | 0 | 40.0M |
| vectors | 0.2% | 2.8% | 46.8M | 1.2M |
| oo | 0.9% | 0.0% | 36.6M | 2.0M |
| nbody | 1.8% | 100% | 52.5M | 7.5M |
| nbody_arr | 1.8% | 100% | 0 | 60.0M |
| entities | 2.3% | 0.3% | 39.1M | 1.4M |
| particles | 14.8% | 0.1% | 0 | 69.1M |
| hashtab (for contrast) | 96.5% | 100% | 0 | 0.7M |

What a field access costs today (nbody's `bj.vx = bj.vx + dx * bm`):

- **The read** is a call to `$lua_index_ic_cell`. It checks the shape against
  the site's inline cache, loads `$vals[pos]`, tests for `$FMark`, and returns
  a four-value cell (tag, i64, f64, anyref).
- **The use** is maybe-typed arithmetic that branches on the tag.
- **The store** boxes the result into a new `$LuaFloat` (`$box_num`; 163
  call sites in `advance` alone), so every store allocates.
- **Unboxed float storage doesn't help.** `$fvals` exists, but only typed
  writers use it, and nbody's fields hold both integers (the sun's `x = 0`)
  and floats, so every store takes the boxed path.

The compiler cannot do better today because it knows nothing about tables. A
table value is `anyref`, and so is every field, element, parameter that
receives a table, and function stored in a table. The numeric analyses
(note 22, signature inference) stop at the first table read.

## What it is worth

`bench/micro/field-access.wat` (driver `field-access.mjs`) times four field
reads and two writes on one of eight objects, four ways, on Node 26 / V8:

| representation | ns / iteration |
|---|---:|
| typed: locals of type `(ref $L)`, `$L` a struct with `f64` fields | 0.56 |
| cast: values are `anyref`, one `ref.cast (ref $L)` per object use | 0.56 |
| farr: shape guard per access, values in an `f64` array | 0.98 |
| boxed: shape guard, `anyref` slots, a `$LuaFloat` per store (today) | 7.6 |

Three conclusions:

1. **Unboxing is most of the gain** (7.6 → 1.0). Most of that is the
   allocation per store.
2. **A real struct layout gains another 1.75×** over guarded unboxed arrays.
   That saves one indirection and a bounds check per access.
3. **A cast to a `final` struct type costs nothing measurable.** V8 compiles
   it to a map compare. So a layout reached through `anyref` (an element of
   a generic array, a parameter) is as fast as a statically typed one. The
   design never needs to make every container typed before a field access
   can be fast.

A rough bound for nbody: about 80M field accesses at roughly 1.2 ns saved
each is about 0.1 s of its 0.33 s, before counting the arithmetic that
becomes typed once the reads are.

## Linear memory doesn't help here

The constraints now allow linear memory (CLAUDE.md, "Constraints"), and it
was the natural place to look for unboxed storage: NaN-boxing, raw `f64`
slabs. The measurement says WasmGC already gives it.
- **Struct fields already store `f64`/`i64` raw**, and the "typed" row is as
  fast as the hardware allows for this loop.
- **NaN-boxing can't hold GC references.** A Lua value that may be a
  table can't live in linear memory without a handle table, which costs
  more than the cast it would replace.

This design stays in WasmGC. Linear memory remains open for other items,
such as large numeric arrays handed to the host or SIMD over `v128`
elements, if a measurement ever favours it.

## Design

The approach is closest to Bun's AOT compiler ([how it
works](https://bun.com/bun-aot-how)). Each object literal gets a fixed
layout with raw numeric fields. A field's type is the join of every store to
it, and a whole-program fixpoint over all functions decides those types.
Anything that reaches code the compiler can't see goes to "anything". One
difference from Bun: there is no runtime type feedback in either system, and
here even the speculation is avoided where a proof exists. A layout field is
typed only when every store to it is visible.

### 1. The analysis: allocation sites, points-to and field types

A new whole-program pass, `layout.c`, runs before codegen alongside
`infer_signatures`. Its abstract values are:

- **numbers**: `int`, `float`, `num` (both), as today
- **other primitives**: `nil`, `bool`, `string`
- **`tables(S)`**: a set of *allocation sites*. A site is a table constructor
  expression, or a builtin that returns a fresh table (`table.pack`,
  `setmetatable`'s argument passes through).
- **`funcs(F)`**: a set of function literals. This replaces the syntactic
  binding of `compute_func_bindings` with one that sees through tables,
  parameters and upvalues.
- **top**: anything.

The pass is Andersen-style and context-insensitive, a monotone fixpoint over
these nodes:

- each local slot, upvalue origin, parameter, return, and (in globally
  closed programs) each global
- per allocation site: each constant string key `site.k`, one integer-element
  pseudo-field `site[]`, and the metatable pseudo-field `site.meta`

Call edges come from the `funcs(F)` sets as they grow, the same discovery
loop as Bun's "Link" step. Multiple results and varargs map to per-position
nodes where the arity is static and to top where it isn't.

Builtins get transfer functions:
- `setmetatable` stores into `.meta` and returns its argument.
- `rawget`/`rawset` with a constant key behave like `t.k`.
- `ipairs`, `pairs` and `next` read `[]` and every field.
- `table.insert`/`remove` write and read `[]`.
- `pcall` adds a call edge.
- Library functions return their documented primitive types.

Any builtin without a model makes its table arguments **escape**.

**Escape** puts a site's fields at top and makes the site *ineligible*. It
happens on:
- a store with a dynamic key that may be a string (`t[k] = v` where `k` is
  not proven to be a number) into a set containing the site
- `rawset` with such a key
- flowing into a builtin with no model
- `debug.*` setters
- any program that is not globally closed (`_G`, `_ENV`, a dynamic `load`,
  `require` of an unknown module) or uses `--embed-api`: every site escapes,
  and the program compiles exactly as today

### 2. Layouts

An eligible site gets a layout when its constructor assigns constant string
keys (`{x = ..., y = ...}`). The layout's fields are those keys, minus any
key that some store may set to nil. A layout field is therefore always
present, and that is what keeps it out of metatable semantics:
- `__index` and `__newindex` only fire for absent keys, and a layout field is
  never absent.
- Keys the constructor doesn't set, and keys that may become nil, stay in the
  ordinary hash part, exactly as today.

Sites with the same key set share one layout, like V8 hidden classes. That
lets nbody's five body constructors, or every `Vec.new` call, be one type.
A layout's field types are the join over its sites. Each type maps to a
struct field:

| field type | storage |
|---|---|
| `int` | `i64` |
| `float` | `f64` |
| `num` | `i64` payload (the int, or the float's bits) + `i8` kind |
| `bool` | `i32` |
| `string` | `(ref $LuaString)` |
| `tables(S)`, one layout | `(ref $L)` |
| anything else | `anyref` |

The types are WasmGC subtypes of `$LuaTable`:

```wat
(type $LuaLayout (sub $LuaTable (struct ...base fields... (field $desc (ref $LDesc)))))
(type $L3 (sub final $LuaLayout (struct ...base fields... (field $desc (ref $LDesc))
                                         (field $x (mut i64)) (field $x_k (mut i8))
                                         (field $vx (mut i64)) (field $vx_k (mut i8)) ...)))
```

Every runtime function that takes a table still works on a layout table. It
has the base fields: the hash part, array part, metatable and id. The typed
fields are invisible to generic code except through `$desc`.

`$LDesc` holds the layout's key list, and a getter and setter (`funcref`s
generated per layout) that read or write a field by slot number as `anyref`.
Generic code gains one step: `$tab_get`, `$tab_set`, `next` and `rawget`
first do `br_on_cast $LuaLayout`, and look the key up in `$desc` before the
hash part.
- **Iteration:** `next` walks the layout fields, then the array part, then
  the hash part. Lua leaves `pairs` order unspecified, so no golden may
  depend on it. A golden that does is a test bug.
- **Generic writes into a field:** these can only come from code the
  analysis saw, and eligibility excludes the string-keyed ones. The setter
  therefore only ever receives in-type values. Under `--check-proofs` it
  checks this and traps otherwise.

### 3. Codegen

- **Constructors.** An eligible constructor becomes one `struct.new $L`. The
  base fields take the shared empty hash state, so a table that never gains
  an extra key allocates nothing more. Today the same constructor allocates
  the struct, a `$vals` array and boxes.
- **Typed locals.** A local, parameter or upvalue whose abstract value is
  `tables(S)`, all with layout `L` (plus possibly `nil`), is held as
  `(ref null $L)`.
  - Where the value arrives as `anyref` (an element read, a call result
    through an indirect call), one `ref.cast` converts it. The microbenchmark
    shows this costs nothing.
  - A nil reaching a cast takes today's error path ("attempt to index a nil
    value").
  - Typed direct-call entries gain `(ref $L)` parameters and results,
    alongside today's `i64`/`f64`.
- **Field access.** `t.x` on a typed local becomes `struct.get $L $x`. With
  `num` it is the payload plus the kind, which is exactly the maybe-typed
  cell that note 22's machinery already consumes. `t.x = v` becomes
  `struct.set` with no allocation.
- **More than one layout.** Where the value may be one of several layouts,
  the access tests each with `br_on_cast`, with the generic path as the
  fallback arm. This is Bun's "diamond" shape. With one layout the guard
  disappears.
- **Explain and count.** New `--explain` causes say why a site has no
  layout. For example: "a dynamic-key store at line M can reach tables built
  at line N", or "field `x` may be set to nil at line M". `--count` ranks
  them like every other cause.

### 4. Typed array parts (phase 2)

The same analysis types the `site[]` pseudo-field. An eligible site whose
elements are all `float`, all `int` or all `num`, and never nil, keeps its
array part in an `(array (mut f64))` or `(array (mut i64))` (`num`: payload
plus a kind array). Out-of-range reads still return nil through the bounds
check. Writes past the end grow the part as today.

This is what spectralnorm, nbody_arr, fannkuch and particles need (40–128M
integer-key reads each). It replaces the `$FMark`/`$farr` scheme for those
sites. Today an unboxed element is re-boxed on every generic read: the
`struct.new $LuaFloat` in the inlined integer-key read path.

spectralnorm also needs something this note doesn't cover. Its accumulator
starts as `local a = 0` and becomes a float on the first iteration, so it
stays `num` (checked) even with a typed array. Splitting the first iteration
out (loop peeling, or Bun's typed and generic loop versions) is a separate
item.

### 5. Direct method calls (phase 3)

`obj:m(...)` can become a direct call when all of these hold:
- `obj` is `tables(S)` with layout `L`
- `m` is not a field of `L` and cannot be a hash key of `S` (no static store
  names `m`, and the sites are eligible)
- `S.meta` is `tables({C})` with `C.__index = C`
- `C.m` is `funcs({f})`

The call then goes straight to `f`'s typed entry. The metatable chain is
resolved at compile time, and any proof gap falls back to today's
`$lua_index_ic_cell` path. This targets the 99.7% indirect calls of `oo` and
`entities`, and it lets the callee's `self` parameter be `(ref $L)`, so the
method body's field accesses are typed too.

### 6. Scalar replacement (phase 4, maybe)

A layout table that never escapes its function (vectors' `Vec.new(...)`
temporaries once phase 3 inlines the methods) needs no allocation. Before
building this, check whether V8's optimizing tier already does escape
analysis on WasmGC allocations. If it does, phases 1 and 3 give it what it
needs, and this phase is unnecessary.

## Phases and how each is judged

Each phase lands behind fixtures first, as the phase rule requires. Each one
is A/B'd with `RUNS=5 scripts/bench.sh` on the wall clock against the
previous commit, and with `scripts/count.sh` to confirm the hot sites moved.

| phase | adds | expected to move |
|---|---|---|
| 0 | the analysis, `--explain` causes, no codegen change | nothing (a dump of sites, layouts and field types, checked by goldens) |
| 1 | layouts, typed locals, typed direct-call params | nbody, oo, entities, vectors, tilemap |
| 2 | typed array parts | spectralnorm, nbody_arr, fannkuch, particles |
| 3 | direct method calls through known metatables | oo, entities, vectors |
| 4 | scalar replacement (only if V8 doesn't already) | vectors |

## Testing

- **Fixtures per semantic edge:**
  - `pairs` and `next` over a layout table see every field, array element
    and hash key exactly once.
  - `rawget`/`rawset` and `t[k]` with a dynamic key that names a layout field.
  - `__index`/`__newindex` on keys outside the layout.
  - `math.type` of a `num` field after integer and float stores.
  - A layout table as a table key, in `table.sort`/`concat`/`unpack`, passed
    through `pcall`, captured as an upvalue, and returned through multiple
    results.
  - A site that becomes ineligible because of one late dynamic-key store,
    which must still be correct.
- **Differential:** `diff-fuzz.mjs` gains a table phase: random constructors,
  field stores, `pairs` folded into an order-independent sum, and metatables,
  diffed against `lua5.5`.
- **Proofs:** `--check-proofs` checks each layout assumption as the program
  runs:
  - a generic setter receiving an out-of-type value
  - a `ref.cast` that would fail where the analysis claimed a single layout
  - a field claimed non-nil being set to nil

  `test_e2e_proofs_*` runs every fixture that way, as for the existing
  specializations.
- **Both levels:** `-O0` keeps today's representation (no layouts), so the
  `test_e2e_o0_*` loop keeps guarding the fallback.

## Decisions (2026-11-27)

The three open questions of the draft were settled in review. Each one
starts with the simpler option, and a measurement decides whether to go
further.

1. **Points-to precision: context-insensitive first.** Every call of a
   helper like `Vec.new` shares one summary, so callers passing integers and
   floats merge a field to `num`, which is unboxed but tag-checked. Add
   context sensitivity (per call site or per argument types) only where
   `--count`/`--explain` show merged `num` fields costing time.
2. **A store that doesn't fit: all-or-nothing first.** A site that a dynamic
   string-key store can reach gets no layout, so typed reads need no guard.
   `--explain` names the disqualifying store. Bun-style spilling (a per-table
   spilled bitmask and a guard on typed reads of spillable fields) comes later,
   and only if real programs lose layouts this way.
3. **Memory per layout table: full `$LuaTable` base first.** Layout tables
   carry all of today's base fields, so every generic runtime path works on
   them unchanged. Measure allocation and GC on vectors and entities
   (`--trace-gc`, the wall-clock A/B). Slim the base to metatable, id,
   descriptor and a lazily allocated overflow table only if that shows it
   matters.

## Phase 0 findings (2026-11-27)

Implemented as designed, with a few details settled along the way:

- **Positions.** Eight result and argument positions are tracked one by one,
  and a ninth stands for "the rest".
- **Escape lines.** The dump names the line where each site escapes.
- **Closed-world exceptions.** A program that names `debug` other than for
  `debug.traceback` / `debug.getmetatable` isn't analyzed.
  `debug.setmetatable` can give strings or numbers a metatable, after which
  any operator may call anything.
- **Speed.** The whole fixpoint takes milliseconds: 95 sites in the
  official suite's `sort.lua` take 7 ms.
- **Robustness.** It ran under ASan/UBSan over every Lua file in the
  repository, and over the official suite with its `require`/`load`/`_ENV`
  lines removed, with no errors.

What it says about the benchmarks:

| bench | layouts found | field types |
|---|---|---|
| nbody | one layout for all five bodies | `mass` float; `x y z vx vy vz` integer\|float (the sun starts at `0`) |
| oo | `Vec {x, y}`, `Particle {id, ...}` | `x, y` integer\|float |
| entities | `Vec`, the entity record, the class metatables | `hp, w, h` integer, `alive` boolean, `state` string, `age` integer\|float |
| vectors | `Vec3 {x, y, z}` | integer\|float\|table (see 1 below) |

Method calls resolve: `p:step()` in oo, `o:update()` in entities (three
classes, so three targets), and every `Vec3` method in vectors reach one
known function.

Precision gaps that later phases must close:

1. **Type tests don't narrow.** Vectors' `__mul` branches on
   `type(a) == "number"`. A flow-insensitive analysis merges both branches,
   so a `Vec3` field may hold a table, and the layout's fields become
   `anyref`-like. Narrowing locals under `type(x) == "..."` tests needs a
   flow-sensitive pass over each function. Phase 1 needs this for vectors.
2. **Fields assigned after the constructor may be absent.** Class methods
   are usually stored after `local C = {}` (`function C.m() ... end`), so a
   flow-insensitive analysis can't prove they're present when read.
   - Reads include nil, and fall through `__index` to the parent class
     (`Derived.new` may be `Base.new`, `tests/layout/methods.lua`).
   - Phase 3 needs an "initialization phase" rule: stores in straight-line
     main-chunk code right after the constructor, before anything can read
     the table, count as constructor keys.
3. **Element reads include nil** (out of range), so typed locals fed from
   arrays need a null check before their first field access. That costs
   little; the cast already does it.
4. **`ipairs` values include nil.** This is conservative: the loop stops at
   the first nil, so the value is never nil inside the body. It's cheap to
   refine when phase 1 needs it.

## Phase 1 as built (2026-11-27)

Three commits: `43778e8` (layout structs, and field access through a cast),
`d4567f8` (typed reads and the `mixed-field` explain cause), plus the
analysis of phase 0. Where it differs from the plan above:

- **Generic code reaches layout fields through markers, not a descriptor
  lookup.** A layout table's shape lists its layout keys like any table's.
  Their value slots hold an `$LMark` naming the struct field, and generic
  readers and writers resolve it through the layout's getter and setter.
  - Readers go through `$hval`: `next`, the inline caches, the hash-part
    getters.
  - Writers go through `$hset` / `$hset_f`.

  This reuses the shapes and inline caches unchanged, and a table shares a
  shape with ordinary tables of the same keys. The alternative,
  `br_on_cast $LuaLayout` in every generic accessor, would have touched
  about 60 sites instead of about 25.
- **No typed locals, no proof needed for the fast path.** A constant-key
  access whose receiver may be a layout table calls a generated function
  with the inline-cache entry's signature. It does a `ref.test` per possible
  layout, then `struct.get` / `struct.set`, and otherwise falls back to the
  entry. Each layout's struct type is `final`, so the test alone proves the
  field is present and of its kind. The microbenchmark showed the cast costs
  nothing, so locals of type `(ref $L)` would buy nothing.
- **Typed reads need a proof.** A read whose receiver can only be one
  layout's table (or nil) is proven after the fixpoint (`prove_reads`). For
  an int or float field, `expr_is_int` / `expr_is_float` hold, so the
  numeric analyses type the locals it feeds. The read emits as a raw
  `i64`/`f64`, and a nil receiver raises the ordinary error.
- **Mixed constructors qualify.** A constructor's always-present constant
  keys are its layout. Its other entries are stored the ordinary way right
  after the struct is built: a key that may be nil, `k = nil`, positional
  values. A constructor with none of those keys, a computed key or a
  multi-value tail gets no layout.
- **`--explain` reports `mixed-field`.** A proven read of an int-or-float
  field gets this cause, naming where an integer and a float are first
  stored. When the store is from a variable, it names where the number
  reached the variable.
- **Not built:**
  - `--check-proofs` checks for layouts. A setter given a value its field
    can't hold traps through `$layout_mismatch`.
  - Explain causes for sites that get no layout: `--dump-layouts` gives the
    reason.

Results, wall clock, best of 5, against main before layouts:

| bench | before | after |
|---|---:|---:|
| nbody | 0.324 | 0.212 |
| oo | 0.222 | 0.187 |
| entities | 0.419 | 0.386 |
| vectors | 0.525 | 0.475 |
| tilemap | 0.166 | 0.155 |

Every other benchmark is unchanged.

The main limit is `num` fields (integer and float). nbody's sun is built
with `x = 0`, so every body's fields hold both kinds and are checked on use.
Written `x = 0.0`, the fields are floats, the reads typed, and nbody runs in
0.070 s (reference Lua: 0.434). `--explain` points at that line. oo and
entities have the same pattern: an integer passed to a vector constructor.
Options for the compiler itself, in order of how much they change:

1. A field written only with integer constants at construction and floats
   everywhere else could be represented as float when the program never
   observes the difference (`math.type`, `//`, `%`, integer division
   semantics, string conversion). That needs an analysis of how the field's
   values are used.
2. Bun's typed/generic versions of the loops and functions that read such
   fields (the plan's item 1 in the performance discussion).

## As built: calls, metamethods, float versions (2026-11-27)

Commits `f11e21b`, `e1e9c7a` and `9caff0d`. Each change landed behind diff
cases checked against reference Lua in every compile mode: `direct_calls`
and `float_versions`.

**What the analysis proves after its fixpoint** (`prove_reads`; all of
these are queried by codegen in O(1)):

- **`prove_call`:** a call or method call whose callee is always one user
  function (or nil), or one builtin read from a variable or library field.
- **`prove_metamethod`:** an arithmetic or bitwise operator, `-x` or `#x`,
  whose metamethod is always one function. Either the left operand is a
  table whose metatable is never missing and holds that handler as a
  present key, or the left operand is always a number and the right one is
  such a table.

**Two precision rules close gap 2 of phase 0:**

- **Initialization phases.** Keys stored right after `local C = {...}` (or
  an inert `setmetatable` of one) are present from the start, as long as
  nothing in between can run code: only `local` declarations of inert
  values, `local function`, and `X.k = <inert>` stores to tables in their
  phase. A class's methods and metamethods are therefore never nil.
- **Born with a metatable.** A table built as `setmetatable({...}, m)`
  never lacks `m`. An absent key reads nil only when there may be no
  metatable, or no `__index`.

**Codegen:**

- **Direct calls through tables.** `direct_call_target` takes the pinned
  callee: `Vec.new(...)`, `obj:m(...)`, a global function. Signature
  inference runs after the layout analysis, so these sites type their
  callee's parameters and results. Unlike a bound local call, such a call
  keeps the call frame the generic path pushes: the depth guard behind
  "stack overflow", and the positions `error(msg, 2)` reports. A callee
  that may be nil raises as the generic call would. `return f(...)` stays a
  proper tail call (`return_call` to the direct entry, frame replaced).
- **Closure identity.** Closures carry their function's index (`$fid`), so
  `--check-proofs` checks which function each direct call reaches.
- **Typed math builtins.** A call pinned to a math builtin, with a
  typed-number argument, computes inline: `f64.sqrt`, the host's Math,
  `abs`, and `floor`/`ceil` of an integer.
- **Direct metamethods.** A pinned operator evaluates its operands into
  temporaries typed as the handler's parameters. It reads the handler from
  the table operand's metatable (a raw read of a present key, through an
  inline cache) and calls the handler's direct entry. Metamethod calls,
  direct or through `$call_mm1`, count against the stack budget without a
  frame entry, so recursion through a metamethod raises "stack overflow".
- **Float versions of loops.** These address the main limit of phase 1.
  - **Counters.** Every int-or-float field has a counter, `$lnum<l>_<s>`:
    how many tables hold an integer there. Constructors, the setter and
    the access functions keep it.
  - **Two copies.** A numeric for that reads or stores such fields, or
    uses maybe-typed locals, is emitted twice. In the float copy those
    locals are `f64` (the view, `c->fview`) and those fields read as
    floats.
  - **When the float copy runs.** At the loop's start, if every counter is
    0 and the live-in maybe-typed locals hold floats.
  - **Why it stays valid.** `layout_float_loop` checks that no user code
    runs in the loop and that no computed-key store reaches such a table.
    The copy stores only floats into those fields and locals; anything it
    can't type gives the version up. Under `--check-proofs` a float read of
    such a field checks its kind.
  - **Limit.** A table that dies holding an integer keeps its counter
    raised, so this pays off for long-lived records (nbody), not
    temporaries.

Results, wall clock, best of 5, against main before phase 3:

| bench | before | after |
|---|---:|---:|
| nbody | 0.212 | 0.071 |
| spectralnorm | 0.520 | 0.193 |
| entities | 0.393 | 0.320 |
| oo | 0.186 | 0.178 |
| vectors | 0.473 | 0.485 |

Every other benchmark is unchanged. The perf backlog has the full table
against reference Lua and LuaJIT.

Open:

- **vectors.** Its metamethods now run in two compiled entries: direct and,
  from the sites that stay generic, the fast entry.
- **Array elements are still checked.** Their reads include nil (out of
  range), so phase 2 needs bounds or per-iteration speculation (Bun's loop
  restart) before typed array parts pay.
- **Polymorphic method calls** (entities' three `update`s) stay indirect;
  their lookups now hit a per-site cache of up to four classes (below).

## As built: type tests, method caches, lengths (2026-11-27)

Commits `7a1510c`, `a7b705b` and `1606558`, behind the diff cases
`type_tests`, `literal_compares` and `raw_length` (every compile mode) and
`tests/layout/narrow.lua`.

- **Type tests narrow the analysis.** The fixpoint stays flow-insensitive,
  with one exception (`narrow_test`, `walk_seq`). A read of a local that is
  never assigned after its declaration is narrowed by the
  `type(x) == "name"` tests in force:
  - inside the arm that tests it, to that type;
  - in later arms, the `else`, and after an arm that always returns, to
    the rest.

  Each read's narrowing is recorded by expression, so the proofs and
  codegen's queries see the values the fixpoint saw. vectors' `__mul`
  (`if type(a) == "number"`) no longer stores tables into number fields.
- **`type(x) == "name"`** (or `~=`), with the frozen builtin `type` and one
  argument, compiles to `$type_is`: the test `basic_type_name` makes, with
  no name and no string compare. A name no value has (`"thread"`,
  `"userdata"`) is false, and its argument is still evaluated.
- **`v == "literal"`** compiles to `$eq_lit_str`: identity, then the bytes
  when `v` is a string, else false. `__eq` needs two tables, so no
  metamethod can run.
- **`setmetatable({...}, mt)`**, with the builtin nothing replaces, is
  inline (`$setmeta_new`). The table is fresh, so it has no `__metatable`
  to protect.
- **Polymorphic method caches.** A method-call site's `$MIC` is a chain of
  up to `$mic_max` (4) entries, each with its own receiver shape, metatable
  shape and class. A miss fills an unused entry or grows the chain; past
  the limit it refills the first.
- **Raw lengths (`prove_len`).** `#x` where x is always a string, or always
  a table whose sites never get a metatable, is the raw length: an integer
  to `expr_is_int`, not opaque to the maybe machinery, emitted as
  `$len_raw`. `--check-proofs` checks the operand (`$pc_len_raw`).

Results, wall clock, against main before phase 3: entities 0.381 -> 0.255,
vectors 0.470 -> 0.449, closures 0.047 -> 0.037. The rest is unchanged.

## Soundness review (2026-11-27)

A review of the analysis against reference Lua found 13 holes. Each is now
a `tests/diff/cases/layout_sound_*` case, run in every compile mode.

**Wrong output, or a trap at a layout field:**

- Builtin models that stopped at position R (8), "R and beyond":
  - `__tostring` from the tenth argument of `print` or `string.format`;
  - a return's values past the 17th;
  - `pcall`'s and `assert`'s results past the 8th.

  A model must cover every fixed argument and the whole tail
  (`args_from`, `multi_from`), not positions 0..R.
- Builtin effects that weren't modelled:
  - `assert(false, v)` raising `v`;
  - `table.insert(t, pos, f())` (the value is the tail);
  - the table library's implicit `__len`;
  - `math.modf` of an integer;
  - the string key `"n"` of `table.pack` and of named vararg tables;
  - `os.time` reading through `__index`.
- An `__index` or `__newindex` chain deeper than the analysis follows
  (depth 6). The table, key and value now escape, so the handlers past the
  limit see unknown arguments.
- Initialization-phase stores were taken as raw. A store into a site whose
  metatable may have `__newindex` now goes through the handler
  (`may_newindex`).
- A constructor inside a float version of a loop could raise a counter the
  version relied on. A loop that builds a table with an int-or-float field
  no longer gets a float version.
- A fixpoint that hit the 1000-round cap was used anyway. Now the program
  is "not analyzed".

A value that reaches a layout field the analysis didn't predict hits
`$layout_mismatch`: a bare `unreachable`, or under `--check-proofs` a
message first.

## As built: OO call paths (2026-11-27)

Commits `f934ecf` through `3d3c9db`, each behind a diff case run in every
compile mode. These work on how OO code reaches its methods and metamethods:

- **Nil-guarded direct metamethods.** A table operand that may also be nil
  (an array element) gets the direct call; a nil takes the generic operator
  (`metamethod_nil_operand`).
- **Table-only locals aren't maybe-typed.** A local the analysis shows
  never holds a number or string stays a plain slot, so its operators reach
  their handlers (`layout_never_number`).
- **Generic-only functions infer with untyped arguments.** Signature
  inference runs twice: the first finds which functions direct calls reach,
  the second pins the others' parameters to "any", so a super call inside
  a method reached only generically goes direct.
- **The __index chain cache** (`$XIC`, runtime/prelude/index.wat): a read of
  a key the receiver lacks caches the chain that resolves it, shape by
  shape (`index_chain_cache`).
- **Cell parameters** (`FuncSig.cell`): a direct entry takes an
  int-or-float parameter as a maybe cell when it computes with it or stores
  it into an unboxed field; layout constructors take int, float and
  int-or-float fields unboxed. This removed the box/unbox of every
  `vec(a.x + b.x, ...)` (`cell_params`).
- **Aliases in initialization phases.** `C.__add = C.add` reads a key
  stored earlier in the phase: a raw read, so the phase continues
  (`phase_read`). A method call's receiver no longer counts as a
  multi-value argument, so `a:f():g()` calls each method directly.
- **Closures made once.** A function expression run at most once (in the
  main chunk or a run-once function, outside loops, with no goto) keeps its
  closure in `$clo<f>`. A pinned method call whose lookup runs no code
  (`raw_lookup`) and a direct metamethod take the callee from there instead
  of an inline cache. Under `--check-proofs`, the lookup runs and must find
  that closure (`closure_once`).

Per-caller allocation sites (context-sensitive heap cloning) were
measured first and set aside. Hand-splitting entities' constructors bounds
them at about 5%. They also need a metatable strong update, because a
subclass constructor re-metatables the table its base constructor built.

## As built: restartable versions of loops (2026-11-27)

Commits `3eaa221`, `98001f3` and `d2c4a84`: Bun's loop versioning with
iteration restart, for array elements (`stmt.c`, `SpecLoop`). The float
version of a numeric `for` with an integer counter becomes a "typed copy"
that can hand any iteration to the generic copy.

- **Speculated reads.** `t[k]`, where the analysis says `t`'s elements
  are only numbers (`layout_elems_numeric`), reads as an `f64` or an `i64`
  behind a check: a table, `k` in its array part, the right kind there. A
  failed check branches to `$sr`, and the generic copy runs that iteration.
- **The boundary.** A restart is sound only while the iteration has done
  nothing visible. So every check runs before the body's first statement
  with an effect: a store, an assignment to a local from outside the loop,
  a call statement.
  - A read past the boundary is checked at it ("hoisted"), when its table
    and key are variables the rest of the iteration doesn't assign.
  - The check also fetches it into a local (`$svf`/`$svi`), when no
    earlier store in the iteration can write that element.
  - Stores of the wrong kind into a table a later read can be give the
    speculation up (`spec_stores_ok`, by allocation sites and statement
    order).
- **Kinds and leniency.**
  - Maybe-typed locals get an integer or a float view, from the analysis's
    value set for them (`layout_local_num`).
  - A float read whose arithmetic would make a float of an integer anyway
    (`/`, `^`, or a float other operand) is lenient: it takes an integer
    element too, converted as Lua would convert it.
  - Checks unbox boxed floats in place.
- **Re-entry.** The loop sets up once. When the version's entry checks fail
  (an integer accumulator), one generic iteration runs and the checks run
  again. Failed reads do the same, until `SPEC_RESTARTS` (8) of them, after
  which the loop stays generic.
- **Calls.** A float version may call a pure function (`fn_float_pure`:
  typed number parameters, arithmetic on locals, calls only to math
  builtins and other pure functions), through a direct call without a call
  frame.
- **Where.** Loops nested in the main chunk's outlined loops qualify. A
  version whose view would drop a local a nested loop uses is left to the
  nested loops.
- **Testing.** `--spec-fail=N` makes every Nth check fail
  (`test_diff_reference_specfail`). Under `--check-proofs`, reads past the
  boundary are checked again, and the diff cases `spec_restart`,
  `spec_lenient` and `float_version_calls` each fail when one of these rules
  is removed.

Wall clock against before this work: nbody_arr 0.212 -> 0.119, spectralnorm
0.193 -> 0.104, particles 0.423 -> 0.338.
