# lua2wasm

Ahead-of-time compiler: **Lua 5.5 source → standalone WebAssembly**, written in
C23. No interpreter, no bytecode VM, no bundled GC. Long-form mission in
[`GOAL.md`](GOAL.md); full feature matrix in [`README.md`](README.md).

## Direction

`main` is the **performance** compiler. The goal is runtime speed of the emitted
program, and it uses whatever tricks it takes. Compile time and the compiler's
readability come second. The clean, didactic version (simplest code, modern wasm
features showcased, no perf work) lives on the `teaching` branch, which never
merges back. Fixes to the shared frontend (lexer, parser, `wat2wasm`) can be
cherry-picked across.

## Constraints

- **No bytecode interpreter** (hard). Everything is statically lowered to WASM.
  Code not lowerable at compile time is a compile-time *error*, not a runtime path.
- **Memory management is open** (loosened 2026-11). Today every Lua value is a
  host-GC object: `$LuaString` wraps `(array i8)`, `$LuaTable` is a WasmGC
  struct, `$LuaClosure` is a struct of `(funcref, upvalues)`. Linear memory, a
  hand-rolled allocator, NaN-boxing, or a bundled GC for some or all values are
  all allowed **when a measurement shows they win** (A/B with `scripts/bench.sh`,
  wall clock, see `docs/perf-backlog.md`). Keep the WasmGC path where it is
  as fast.
- Output leans on WasmGC + typed function refs + exception-handling proposals
  (`i31ref`, `rec` groups, `call_ref`, `try_table`) as long as they are the fast
  option. The emitted module must run on shipped engines (Node ≥ 22, current
  browsers), with no experimental flags beyond what `runtime/host.mjs` already
  passes.

## Build & test

```sh
CC=clang cmake -S . -B build -G Ninja      # configure (Debug by default)
cmake --build build                        # build the native compiler
ctest --test-dir build --output-on-failure # run the full suite (must be green)
```

Run a single test: `ctest --test-dir build -R test_e2e_<name> --output-on-failure`.
Benchmarks vs reference Lua: `scripts/bench.sh [name...]` (`bench/*.lua`; `RUNS=3` keeps the fastest, `L2W_FLAGS=-O0` times the boxed fallback).
**Performance work starts at [`docs/perf-backlog.md`](docs/perf-backlog.md)**: the remaining
bottlenecks ranked with evidence and fix sketches, and how to measure (`scripts/profile.sh`,
`scripts/micro.sh bench/micro/*.lua`).

Needs: clang ≥ 19 (C23 `#embed` of the prelude), cmake ≥ 3.25, Node ≥ 22.
The WAT→wasm assembler is built in (`src/wat2wasm.c`, also the standalone
`wat2wasm` CLI), so Binaryen's `wasm-as` is no longer required — it's only
used as an optional differential oracle by the `wat2wasm` unit tests.

## Compile & run a Lua program

```sh
./build/lua2wasm input.lua -o out.wasm   # binary module directly (-o out.wat for text)
node --experimental-wasm-exnref runtime/host.mjs out.wasm
```

Multi-file: `-m util.lua` makes `require("util")` work (baked in at compile time).
`--explain` (no `-o` needed) reports what took a slow path and why, ranked by loop
work (`src/codegen/explain.c`; goldens in `tests/explain/`, `test_explain`).
`scripts/count.sh FILE.lua` ranks the same report by measured execution counts
(`--count` build → host writes `<wasm>.counts` → `--explain --counts=FILE`;
`src/codegen/count.c`, `test_count`). Measure with it before choosing what to specialize.
`--dump-layouts` prints the whole-program table analysis of design note 26
(`src/codegen/layout.c`: allocation sites, layouts, field types, call targets;
goldens in `tests/layout/`, `test_layouts`). At the default level, record
constructors it lays out build typed WasmGC structs (`$LuaLayout` subtypes);
generic runtime code reaches their fields through `$LMark` value slots
(`$hval` / `$hset` in `runtime/prelude/tables.wat`), so any code that reads or
writes a table's `$vals` must go through those. `layout_generic` (diff case)
drives layout tables through the generic paths. Invariants a change must keep
(note 26, "As built"):
- Every store into an int-or-float layout field updates its counter
  (`$lnum<l>_<s>`, `emit_num_count` in layout.c). The float versions of loops
  trust it.
- A closure's `$fid` is its function's index (-1 for builtins). Direct calls
  the analysis pinned are checked against it under `--check-proofs`.
- Calls the analysis pins (`prove_call`, `prove_metamethod`) go direct only
  when sound for every value the analysis says the callee or handler can be;
  extend the analysis's builtin models (`call_builtin`) before relying on a
  new builtin.
Compatibility scorecard over the official Lua suite: `scripts/smoke-official-tests.sh`.

## Freestanding wasm build (the compiler, compiled to wasm)

`scripts/build-wasm.sh` cross-compiles the compiler itself to a freestanding
`wasm32-unknown-unknown` module with **plain clang + wasm-ld — no Emscripten,
no wasi-sdk**. It's an ordinary linear-memory wasm, a separate concern from how
the *Lua programs it emits* manage memory. The libc
it needs is hand-rolled in `src/freestanding/` (mem/str/ctype, an explicit
free-list allocator, a `vsnprintf` whose `%g` matches glibc, the vendored David
Gay `dtoa.c` for `strtod`/`%.17g`, and the Wasm-EH `setjmp/longjmp` support
shim for `wat2wasm.c`). It imports only `env.abort`/`env.log` and exports the
five `lua2wasm_*` entries (see `src/wasm_entry.c`) plus `malloc`/`free`/`memory`.
`runtime/lua2wasm-wasm.mjs` is the host glue; the playground and a C engine
embed it the same way. **Correctness guard:** `test_freestanding` (ctest) builds
the module and asserts its WAT + assembled-wasm output is byte-identical to the
native build across every e2e fixture; `test_freestanding_fmt` differentially
checks the freestanding number formatter/parser against glibc. Anything that
touches codegen/`wat2wasm`/the number paths must keep both green. Vendored code
lives in `third_party/` (`dtoa/`, `wasm-sjlj/`) with its upstream license.

`.wasm` output runs dead-code elimination (unreachable functions + globals,
plus the function-type signatures they leave orphaned) by default — `--no-dce`
disables it. Tree-shaking (dropping builtins/libraries the program never
references) is **automatic** for *globally closed* programs — those that never
mention `_G`/`_ENV` and never call `load`/`require`, so the referenced set is
statically complete (a `load` of a chunk the compiler can read is parsed with
the program — `static_load` in parser.c — so it doesn't count) (the `escaped` flag in `compute_live_set`). String
method/field access keeps the `string` library (string metatable `__index`).
`--force-tree-shake` *forces* it even when not closed: each pruned builtin
becomes a `$builtin_removed` stub whose call raises an error naming it. `compute_live_set` also reports `needs_runtime`;
when clear, `$main` skips the `(call $stdlib_init)` entirely (the degenerate
case — the program observes no runtime state). The DCE pass lives in `wat2wasm`
(assembler), so the `wat2wasm` CLI takes `--dce` to opt in.

Numeric/call specialization (int/float unboxing, typed direct-call entries,
comparison specialization) is **on by default**; `-O0` selects the boxed
fallback. The two are behaviour-identical (goldens are shared), so the e2e
suite runs each fixture both ways: the default loop exercises the specialized
path, a `-O0` loop (`test_e2e_o0_*`) guards the fallback, and
`test_diff_reference_o0` reruns the differential cases at `-O0`.

Loops of run-once code (the main chunk, a local function it calls once) are
outlined into functions that return every 64K iterations so V8 can switch them
to optimized code (`src/codegen/outline.c`, design note 24). A third e2e loop
(`test_e2e_chunk1_*`) and `test_diff_reference_chunk1` rerun everything with
`--loop-chunk=1`, so every such loop suspends and resumes on every iteration.
A fourth (`test_e2e_proofs_*`) and `test_diff_reference_proofs` rerun everything
with `--check-proofs` (`src/codegen/proofs.c`): the module checks what the
compiler proved — typed and checked operators against the runtime helpers,
read-only stdlib reads against their lookups, run-once functions — and traps
where one fails. A new specialization should get a check there.

## The phase rule — *if you can't print it, you didn't build it*

New language features land behind an end-to-end fixture **before** parser syntax:

1. Add `tests/fixtures/<feature>.lua` that prints what the feature enables.
2. Add a row to `tests/e2e/manifest.tsv` (`<name>\t<fixture>`) + a golden in
   `tests/e2e/expected/<name>.txt` (capture with `tests/e2e/regen.sh`). CMake
   auto-registers `test_e2e_<name>`. Custom drivers (stdin/stderr/`-m`/multi-run)
   get a standalone `tests/test_e2e_<feature>.sh` registered in `CMakeLists.txt`.
3. Confirm it fails for the right reason; then implement lexer → parser → codegen.
4. Land fixture + harness + implementation in **one commit**.

Bug fixes follow the same shape: failing test first, fix second, same commit.

## Property-based & differential testing

The phase-rule goldens above pin one output per case. For logic-heavy code —
lexer, parser, pattern matcher, number formatter/parser, table-key
normalization — also assert *properties* that hold across many inputs.

The property oracle is **reference Lua 5.5**; the master invariant is
`run(compile(p)) == lua5.5(p)` for any program `p`. It lives in
`scripts/diff-test.sh` (CTest `test_diff_reference`): a curated corpus under
`tests/diff/cases/*.lua` diffed against goldens captured from `lua5.5`
(`scripts/diff-test.sh --regen`; `lua5.5` needed only at regen time).
`tests/diff/manifest.tsv` tags each case `pass` (must match) or `xfail` (a
captured bug — the harness goes red if it *starts* matching, so you promote it
to `pass`). `scripts/smoke-official-tests.sh` scores the upstream Lua suite.

Reach for a property instead of a single golden when the input space is large
and the rule is declarative (matcher, formatter, arithmetic, key
normalization): enumerate or generate inputs and diff the batch against
`lua5.5`. Stick to invariants reference Lua actually obeys — e.g.
`string.char(string.byte(s, 1, #s)) == s` for any byte string and "integer ops
wrap mod 2^64" hold; `tonumber(tostring(x))` is *not* a float identity (Lua
prints lossy `%.14g`).

Generative coverage lives in `scripts/diff-fuzz.mjs`: it emits random Lua in
the supported subset, runs each program through both `lua2wasm`→node and
`lua5.5`, and reports/shrinks any divergence (seeded — a seed reproduces a
program). It needs `lua5.5` live (like `--regen`) so it is a local/nightly
discovery tool, **not** part of `ctest`; its findings are the durable net.
Expressions are pcall-wrapped (`print(ok, ...)`) so error *text* is never
diffed (semantic-not-textual). It deliberately skips non-portable ops
(transcendentals, `^` with fractional exponent, NaN sign). When it finds a
counterexample, **shrink it and check it in as a `tests/diff` case** (the
`--emit NAME` flag scaffolds one as `xfail`) before fixing, then promote to
`pass`. Run: `node scripts/diff-fuzz.mjs --count 5000 [--phase numeric|format]`.

## Conventions

- C23, four-space indents, enforced by clang-format (`.clang-format`). Run
  `cmake --build build --target format` (or enable `.githooks/pre-commit` via
  `git config core.hooksPath .githooks`). Keep `-Wall -Wextra -Wpedantic` clean.
- The runtime prelude is `runtime/prelude/*.wat` (one file per topic: types, host
  imports, operators, tables, indexing, calls, errors, each library, ...),
  embedded via C23 `#embed` in the order `src/codegen/module.c` lists — edit it
  as WAT, not as a C string. A new file must be added to that list. Editing any
  of them re-links `src/codegen/module.c`.
- Reuse codegen helpers (`emit_args_array`, etc.) over re-open-coding multi-value
  patterns.
- Error messages: match reference Lua **semantically**, not 1:1 on text/chunk-name.
- Conventional Commits (`feat:`/`fix:`/`refactor:`/`test:`/`docs:`/`chore:`/`build:`),
  scope when helpful. **No AI-attribution trailers.** Commit directly to `main`
  (solo project). No emoji in source/commits unless asked.

## Layout

| Path | Job |
|------|-----|
| `src/lexer.{c,h}`   | full Lua 5.5 lexer |
| `src/parser.{c,h}`  | recursive-descent + Pratt; scope & upvalue analysis |
| `src/ast.{c,h}`     | tagged-union AST, bump-allocator pool |
| `src/codegen.h`     | the code generator's entry point, `codegen_module` |
| `src/codegen/`      | the code generator (emits WAT via `WatBuilder`): `internal.h` (the `CG` context, shared types, cross-module API), `strings.c` (constant strings), `analysis.c` (slot analyses, bindings, signatures), `expr.c`, `maybe.c` (maybe-typed lowering), `arrays.c` (inline array-part paths of integer-key reads/writes), `stmt.c` (statements, function bodies), `outline.c` (run-once loops become resumable functions), `module.c` (module assembly; embeds `runtime/prelude/`) |
| `src/builtins.{c,h}`| single source of truth: builtin name → wasm symbol |
| `src/wat_builder.{c,h}` | dynamic WAT string buffer |
| `src/wat2wasm.{c,h}`| self-contained WAT→wasm binary assembler (lib + `wat2wasm` CLI) |
| `src/xalloc.{c,h}`  | OOM-aborting malloc/realloc wrappers used across the compiler |
| `src/wasm_entry.c`  | `export_name` shim for the freestanding wasm build (playground / embed) |
| `src/freestanding/` | minimal libc for that build: mem/str/ctype, allocator, vsnprintf, vendored dtoa + Wasm-EH setjmp shim |
| `runtime/prelude/`  | the runtime, as hand-written WAT embedded into every module |
| `runtime/host.mjs`  | reference host that runs a compiled module |
| `runtime/lua2wasm-wasm.mjs` | host glue for the freestanding compiler module |
| `runtime/playground.html` | in-browser editor + compile + run (plain-clang wasm, no Emscripten) |
| `tests/e2e/`        | data-driven e2e suite (manifest + goldens) |

Backlogs: performance work in `docs/perf-backlog.md`; known divergences from
reference Lua are the `xfail` rows of `tests/diff/manifest.tsv`; larger features
in the README's "Deferred / planned". Open a discussion before large changes.
