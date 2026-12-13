# Performance backlog

Bottlenecks with the evidence and a fix sketch for each, what has landed
(Done) and what was measured and set aside. Snapshot of 2026-10-09, after
working through the lists of 2026-10-08 and 2026-10-09. Update it when an
item lands or a measurement changes.

## Where we stand

Seconds, best of three, on one machine, Node 26, 2026-11-27 (after design
note 26: table layouts, direct calls and metamethods, float versions, type
tests, polymorphic method caches, raw lengths, nil-guarded direct
metamethods, table-only locals, generic-only signature inference, the
__index chain cache, cell parameters, init-phase aliases and closures made
once; load average under 3, with other work running on the machine).
`TIME` is `os.clock()`, CPU time, which for lua2wasm includes V8's
background compiler and parallel GC threads; `wall` is the same run timed
by the wall clock (`LUA2WASM_CLOCK=wall`), the fairer comparison with
single-threaded Lua. LuaJIT is there for scale.

| bench | lua5.5 | luajit | lua2wasm | ratio | wall | wall ratio |
|---|---:|---:|---:|---:|---:|---:|
| nbody | 0.434 | 0.040 | 0.068 | 0.16× | 0.062 | 0.14× |
| vectors | 1.087 | 0.531 | 0.233 | 0.21× | 0.209 | 0.19× |
| spectralnorm | 0.895 | 0.035 | 0.200 | 0.22× | 0.193 | 0.22× |
| oo | 0.456 | 0.072 | 0.112 | 0.25× | 0.102 | 0.22× |
| entities | 0.683 | 0.077 | 0.202 | 0.30× | 0.160 | 0.23× |
| binarytrees | 0.361 | 0.173 | 0.116 | 0.32× | 0.086 | 0.24× |
| fannkuch | 0.825 | 0.210 | 0.339 | 0.41× | 0.338 | 0.41× |
| nbody_arr | 0.388 | 0.036 | 0.223 | 0.57× | 0.212 | 0.55× |
| tilemap | 0.305 | 0.129 | 0.210 | 0.69× | 0.157 | 0.51× |
| closures | 0.075 | 0.051 | 0.054 | 0.72× | 0.036 | 0.48× |
| particles | 0.589 | 0.105 | 0.471 | 0.80× | 0.436 | 0.74× |
| hashtab | 0.102 | 0.037 | 0.110 | 1.08× | 0.075 | 0.74× |
| strings | 0.068 | 0.040 | 0.111 | 1.63× | 0.059 | 0.87× |

## Measuring

- `scripts/bench.sh [name...]` — the suite (`RUNS=5` keeps the best run).
  `TIME` is `os.clock()`, the process's CPU time, which **includes V8's
  background compiler and parallel GC threads**; reference Lua is
  single-threaded. The `wall` column reruns lua2wasm with `os.clock()` as wall
  time (`LUA2WASM_CLOCK=wall`, honoured by runtime/host.mjs); on the short
  benchmarks the two differ by a third (strings 0.16 against 0.09).
- `scripts/profile.sh FILE.lua [N]` — self time by wasm function (needs
  Binaryen's `wasm-as` for the name section). `TREE=1` adds the call tree;
  `INLINING=fn` lists V8's inlining decisions while optimizing `$fn`, with
  names.
- `scripts/micro.sh bench/micro/X.lua` — a microbenchmark under `lua5.5` and
  lua2wasm, side by side:
  - `ops.lua`: per-operation costs on optimized code (third run timed);
  - `iter.lua`: ipairs / pairs / closure iterators against a numeric for;
  - `strings_sections.lua`: bench/strings.lua's sections, cold;
  - `strings_warm.lua`: the same sections, first run against warmed up;
  - `hash.lua`: the hash part under insert/delete churn, and number keys
    by structure.
- `lua2wasm --explain FILE.lua` — which operations, calls and global reads
  of a program took a slow path, why, and how much of it runs in loops
  (`--explain=json` for scripts): where specialization gave up, before any
  profiling.
- `scripts/count.sh FILE.lua` — the same report ranked by how often each
  site actually ran (`--count` build, run, `--explain --counts=FILE`; see
  `src/codegen/count.c`), with totals for what ran (`operations run: N%
  typed`, `calls run: N% direct`). Static position misleads: on `entities`
  the top entries are method bodies that no loop contains, and 97.7% of the
  arithmetic that runs is checked, 99.7% of calls are indirect.
- Compiler switches: `-O0` (boxed fallback), `--loop-chunk=0` (no loop
  outlining). `L2W_FLAGS` passes them through bench.sh, micro.sh, profile.sh,
  diff-test.sh and diff-fuzz.mjs.
- V8 flags that answer "what is X worth": `--wasm-inlining-budget=50000`
  (helpers inlined everywhere), `--min-semi-space-size=64` (GC heap growth
  removed), `--wasm-tiering-budget=N` (earlier tier-up), `--trace-gc`
  (its lines interleave with a micro's laps, so each section shows its
  scavenges), `--liftoff-only` / `--no-liftoff` (one tier only),
  `--wasm-sync-tier-up --wasm-tiering-budget=1` (all optimizing compilation
  on the main thread, so the wall clock shows what it costs).
- `grep` on the dev machine is ugrep: a `$` inside a pattern is an anchor, so
  use `grep -F` for WAT names like `$ol_2`.
- An unrelated change can move a benchmark by 5–10% (binarytrees, vectors):
  V8's inlining budget and tier-up timing shift with the module's function
  indices and sizes. Before blaming or crediting a change, A/B it against the
  previous commit with alternating runs on the wall clock, and diff the
  generated user code and `INLINING=` traces. `ops.lua` times each
  operation's third run, which can still start on baseline code if
  optimization finished late: `s:byte(i)` reads 16 or 31 ms depending on the
  build (16 alone).
- One mechanism behind that: V8 scales every function's inlining budget by
  the module's share of small functions (`BudgetScaleFactor` in
  `src/wasm/inlining-tree.h`: the low budget at <= 25% small, the high one at
  >= 50%, linear between; the cap runs 600–6000 wire bytes, the growth factor
  2–5x the function's own size). So adding large runtime functions shrinks
  the budget of unrelated hot code. The table-keyed `$OMap` maps added 19
  functions (16 of them large) to every program that writes tables
  generically: the share fell 40.2% -> 39.4% in entities, its hot loop's cap
  3874 -> 3698, and the `lacc9`/`lacc2` setters stopped being inlined (+3%,
  accepted); binarytrees' `ItemCheck` lost `$tab_get_raw` the same way,
  fixed by answering the empty-hash miss in `$lua_index_ik_truthy` so it no
  longer reaches the slow path. The `budget=min(A, B)` in an `INLINING=`
  trace is (growth x size, cap); compare it across the two builds.

## Backlog

**Table layouts** ([note 26](design/26-table-layouts.md), accepted
2026-11-27; phases 0, 1 and 3 landed with direct metamethods and float
versions of loops, see the note's "As built" sections; then type tests
narrowing the analysis, `type(x) == "name"` and `v == "literal"` as direct
tests, setmetatable of a fresh table inline, method caches of up to four
classes per site, and `#` without a reachable __len as a typed integer
(entities 0.36 -> 0.31, closures 0.061 -> 0.054); then direct
metamethods on a table-or-nil operand, locals that only hold tables kept
out of the maybe-number lowering, and calls inside generic-only functions
inferred with untyped arguments (vectors 0.50 -> 0.35, entities 0.31 ->
0.29); then a cache for keys an __index chain lacks, int-or-float
parameters passed as maybe cells with unboxed constructor fields,
`C.__add = C.add` in initialization phases, chained method calls, and
callees taken from the global of a closure made once (vectors 0.35 ->
0.23, entities 0.29 -> 0.20, oo 0.20 -> 0.11). Open: entities'
`enemies[i]:update` stays indirect because every entity comes from one
constructor site in `Entity.new`; per-caller allocation sites would pin it,
but need a metatable strong update too (Enemy.new re-metatables the table
Entity.new made) and measured at most 5% (hand-split constructors), so
they wait. A fast entry's `return f(...)` to a known function stays an
indirect tail call (only generic entries tail-call direct entries). Array
elements: restartable versions of loops speculate on them (note 26, "As
built: restartable versions"; nbody_arr 0.21 -> 0.12, spectralnorm 0.19 ->
0.10, particles 0.42 -> 0.34); tilemap's loops don't qualify yet. Typed array
parts (phase 2: element reads are int-or-float-or-nil, so they need bounds
or speculation to pay), vectors' metamethods running in two entries, and
int-or-float values in short-lived tables (the field counters don't drop
when a table dies)). `scripts/count.sh` shows that under 3% of the arithmetic that runs
is typed on spectralnorm, vectors, oo, nbody, nbody_arr and entities, because
the operands come out of tables: 37–53M constant-key reads per run on the
OO-style benchmarks, and 40–128M integer-key reads on the array ones. Every
store boxes. `bench/micro/field-access.wat` puts a typed struct field at
0.56 ns per iteration against today's 7.6. The plan is a whole-program
allocation-site analysis, then layout structs, typed array parts and direct
method calls, in phases.

Before note 26, every item of the 2026-10-08 list has landed (under Done) or
was measured and set aside (below), and so has the 2026-10-09 list, which
took on strings, the last benchmark slower than lua5.5 by the wall clock:
bench/strings.lua now runs in 0.061 s against lua5.5's 0.068 (0.087 before;
items 1–3 under Done, item 4 set aside). The analysis that list started
from: the string runtime itself was not the slow part. Warm, it makes short strings faster than lua5.5, which interns each
one and formats integers with `snprintf` (1M of each, ms: `tostring(i)` 16
against 77, a fresh string `==` a constant 16 against 49, `t[fresh key]` 35
against 54, `s:sub` of 6 bytes 19 against 29), and `string.format` runs at a
third of lua5.5's time.
bench/strings.lua's sections before item 1 (`strings_sections.lua` cold, by
the wall clock; `strings_warm.lua` warm), in ms:

| section | lua5.5 | cold (wall) | warm |
|---|---:|---:|---:|
| build | 13.8 | 19–28 | 4.8 |
| tconcat | 2.0 | 5.7 | 3.4 |
| gmatch | 12.8 | 21 | 13.7 |
| gsub | 1.3 | 2.3 | 1.8 |
| byte | 3.3 | 5.0 | 3.8 |
| concat | 3.5 | 10.5 | 12.4 |
| format | 30 | 20 | 10.8 |

The difference was the first run, large strings and surviving ones,
items 1–4. Summed over the sections `TIME` read 172 ms against 83 by the
wall clock: half of the 2.3× that the table at the top read then was V8's
helper threads.

## Measured and set aside

**Short `..` results built in a scratch array** (after "A cache of short
strings", see Done). So that a cache hit would allocate nothing, a short
`..` result and an integer's digits were assembled in one reused 40-byte
array and copied into their own only on a miss. Hits gained ~1 ns (1M
repeated short `..` results 20.7 → 19.4 ms; 14.7 with no cache), misses
paid the extra copy (1M unique 20.2 → 23.6, `tostring(i)` 17.3 → 19.4).
Young allocation in V8 is a pointer bump; a hit's cost is the probe itself —
five sampled loads for the slot, the cache load, a byte-by-byte compare
(WasmGC has no wider loads from an i8 array) — ~5 ns, a third of that loop
(`$str_of_bytes`, its helpers inlined, 32% of the profile).

**Splitting `string.format` for an earlier tier-up** (item 4 of the
2026-10-09 list).
`format` runs 20 ms cold (wall) against 10.8 warm, `gmatch` 21 against
13.7, while the big builtins run on Liftoff and TurboFan compiles them in the
background. `--wasm-sync-tier-up --wasm-tiering-budget=1` (all optimizing
compilation on the main thread) adds ~55 ms to the sections' 83, but
`--trace-wasm-compilation-times` shows the largest function compile is
`$builtin_string_format` at 5 ms. `string.format` 100k times in a fresh
process, by 10k-call blocks: 5.6 ms for the first block (Liftoff, 4–5 ms a
block there), ~3 for the next two, ~1.2 once optimized. The other slow
blocks, 3–4 ms, are scavenges promoting the kept results, which a split
can't reach. A smaller driver would at best shorten the 5 ms compile wait
(~2 ms of Liftoff time), and its helpers would cost calls in steady state
wherever V8 doesn't inline them.

**One GC object per string** (from item 2). Allocating and keeping 200k
short strings as a struct plus its byte array costs 7.2–8.0 ms against 6.2
for the array alone (a standalone wasm loop): 5–8 ns per string, so at most
~4 ms of strings' 87 ms (it makes ~500k strings) and ~1 ms of hashtab's —
before paying for a 4-byte offset on every byte access and four byte loads
per cached-hash read. Not worth rewriting the 360 prelude sites that touch
`$LuaString`.

**Interning short run-time strings** (from item 2). It would pay a hash and
a table probe at every string creation for pointer-equality key compares;
string-key access already runs at a third of lua5.5's time (`ops.lua`: 9
against 26 ms), identity first and cached hashes after. It would have spared
bench/strings.lua's `build` its survivors (item 3: 200k strings, 70
distinct), but WasmGC has no weak references, so an intern table could
never let go of a string without the host's (JS `WeakRef`) help; and on
unique strings interning is what makes lua5.5 slow — keeping 200k unique
short strings takes it 36 ms against our 6. A bounded, lossy cache gets the
repeated case without either cost (Done, "A cache of short strings").

**Wide integers in table slots** (from item 2). An integer from 2^30 up
stored in a table is still a `$LuaInt`; the float storage's marker scheme
could carry it unboxed (a second marker, the i64 in the f64 slot). No
benchmark stores such values in bulk; worth doing for code that keeps
hashes or 64-bit state in arrays.

**A node array for the hash part** (item 6, see Done): conflicts with
shared shapes.

**Every inner loop of an outlined loop in a function of its own** (item 8,
see Done): cost fannkuch / particles 2% and up to 13% module size.

## Done

**Integers tagged in float array parts; integer accumulators enter float
versions** (2026-12, design note 31). A dense float part holds integers
as signalling NaNs. A per-table flag (`$iarr == $g_ftag_mark`) lets loops
that rehoist a table every iteration skip the per-element check. A float
version converts an integer accumulator (`local a = 0`) on entry when its
loop starts `a = a + <float>`. `table.sort` with an integer comparator
sorts an all-integer mixed part through a copy. Wall clock, best of 7 A/B:
particles 0.175 -> 0.123 s, spectralnorm 0.043 -> 0.039, nbody_arr
0.045 -> 0.044; the rest within noise. LuaJIT: 0.102 / 0.033 / 0.034.
What's left on particles: its depth sort's comparator (12%, a call per
compare that returns a boxed boolean), the `alive` reads through a mixed
`$TArr` (it gets nil stores), and `y = 600` making `py` keep tags.

**Read-only stdlib** (2026-11-22). In a globally closed program that never
stores into the stdlib, `math.max(...)` and `print(...)` read the builtin's
closure global (`$g_builtin_math_max`) instead of probing `_G` and then the
library table; the call itself still goes through `$lua_call1`, so frames and
error positions are as before. What thaws a name: an assignment to it (a
function statement included), any store into a library table, a library
table used as a value (`local m = math`, an argument, a method receiver),
`package` (its `loaded` holds every library), and for `string`, any mention
of `getmetatable` or `debug` (`getmetatable("").__index` is the string
table) — `compute_frozen` in module.c; each rule has a `frozen_*` diff case
that fails without it. A loop of `math.max` + `string.byte` + `type`: 0.42 →
0.19 s (lua5.5 0.49). By the wall clock, best of three A/B: tilemap 0.39 →
0.27 s, vectors 0.60 → 0.53, entities 0.55 → 0.53; the rest within noise.
Not done: calling the builtin's entry directly (a `call` instead of the
`call_ref` through the closure) would need the arguments evaluated before
the frame push, as `$lua_call1` does, and was not measured.

**Hash bits in the index entries** (2026-11-12). An index entry was a key's
position + 1, so a probe had to load the key to learn that the slot held
another one. Now the entry carries the top six bits of the key's hash above
the position (`$idx_entry`: 25 bits of position, a table holding at most 2^24
keys, and the tag in bits 25–30), and `$tab_find_str`, `$tab_index_lookup_h`
and their probe loops compare the tag first: a slot holding another key costs
no load of that key, one time in 64 excepted. By the wall clock: hashtab
0.079 → 0.073 s (median of 21), tilemap 2–4% faster; `ops.lua`'s sparse
integer keys 30.0 → 27.3 ms (lua5.5 17.7; 14 before the keys were mixed,
below); 500k keys of one table read back 11.0 → 9.8 ms, overwritten 10.2 →
8.4, 500k absent ones 13.4 → 12.6, inserting them unchanged. Tables that fit
in the cache hardly move (`hash.lua`: 1000 string keys in and out 3.1 → 2.7,
the windows of new keys the same), and strings read 1.6% slower in two A/Bs
of 15 and 21 runs: inside its noise, but never on the faster side. The gain
is all in the inlined first probe — with the tag compared only in the probe
loops nothing moved. What mixing cost the sparse keys is mostly still there,
so the key load was not the main part of it. The likely rest is the branch on
the first slot, which in a table larger than the cache waits on an index load
that missed, and which a mixed index near half full sends both ways. Lowering
the load fits that: rebuilding at one-third full (the index sized at
4.5 × live) on top of the tags gave hashtab 0.069 s, the sparse keys 24.5 ms,
tilemap −4.6%, entities −2.7%, for half as much index again (4.5–9 slots a
key after a rebuild instead of 3–6) — measured, not landed.
`tests/diff/cases/hash_index_tags.lua` guards the lookups (one-slot chains,
shared tags, both ends of the tag, growth, rebuilds); the reach of the
position field was checked once by hand, a table filled to its 2^24 keys
reading every one back and overflowing at the same key as before (0.5 GB and
4 s, so not in the suite).

**Number keys mixed before the index** (2026-11-11). `$lua_hash` gave an
integer key its own value (low ^ high word) and a float the xor of its
words, and the index takes the low bits (`hash & mask`). Keys that differ
only above the mask shared a few slots — 4096 keys read 196k times, in ms
(`hash.lua`; lua5.5 takes 2.6–5.4): `x * 65536 + y` 548, multiples of 4096
153, of 2^20 2358, halves 62, tenths 1057 — and a run of consecutive
integers filled a run of slots that any other key landing in it walked to
the end: 200 string keys read 20k times beside 30,000 consecutive integers
264 ms (alone 0.7), `t[i]` with `t[-i]` 123. Now every number's hash goes
through `$hash_mix` (two multiplies, three xor-shifts): 3.7, 2.3, 4.6, 6.1
and 6.4; 1.5 and 1.0. The price: the identity was a perfect hash for a table
of nothing but integers below its capacity, and those now collide like any
other keys, at up to half load. Scattered and consecutive integers 1.7 → 2.7
and 2.4 (lua5.5 2.8, 2.6); `ops.lua`'s sparse integer keys (500k in one
progression, the index 48% full) 14 → 29.5 (17.7); hashtab 0.071 → 0.078 s
(median of 11, wall — its first section is random integers below 2^20), the
other benchmarks within 2%. Also, missed when this landed, `hash.lua`'s
churn: the windows of new keys 3.4 → 7.2–7.9 (lua5.5 3.6–4.4, and 10–12 at
w = 400 and 3000), 1000 sparse integers in and out 3.1 → 5.5 (3.3). Hash bits
in the index entries (above) won back part of the lookup cost, none of the
churn's. Closures still hash to 0: they have no id.
`tests/fixtures/hash_key_spread.lua` guards it, comparing times within one
run.

**Hash index rebuilds under churn** (2026-11-11). A table's private hash
index is rebuilt when half full (`$tab_insert_owned`), which drops the
entries deleted since; `$tab_index_rebuild` sized the new one at the next
power of two from 2 × (live + 1) up — which can be the very size that is half
full again. A table holding 511 live keys (or 1023, 4095 ...) while others
came and went rebuilt on nearly every insert, O(live) each time, and a table
that only grew rebuilt twice per doubling. Now 3 × (live + 1): at least
live / 2 inserts until the next rebuild, and the same sizes as before for a
growing table. `hash.lua`, 200k inserts each deleting the key inserted w
earlier (ms by the wall clock, lua5.5 in brackets): w = 511 225.7 → 3.4
(3.7), 1023 447 → 3.5 (3.7), 4095 1894 → 3.4 (3.9); w = 400 and 3000, which
never rebuilt early, 4.6 → 3.4 and 4.1 → 3.4. 1000 keys leaving and coming
back, 500 present: strings 30.0 → 3.2 (6.0), sparse integers 24.8 → 3.1
(3.4), tables 31.3 → 3.4 (4.8). hashtab 0.076 → 0.070 s (median of 21,
wall), tilemap 0.184 → 0.175. `tests/fixtures/hash_churn.lua` guards it,
comparing times within one run.

**A cache of short strings** (item 3 of the 2026-10-09 list). Every
string is two GC objects, and a program that keeps them pays the scavenger
to copy each one out of the nursery while V8 grows the nursery (1 → 16 MB):
in bench/strings.lua's `build` (200k strings kept in `parts`) five
scavenges took ~16 of 29 ms. lua5.5 hardly allocates there — interned, the
200k results are 70 strings — but interning needs weak references WasmGC
doesn't have, and costs unique strings (set aside below). Now a string of
2–40 bytes made at run time (a match or capture, `string.sub`, a short `..`
result, an integer's digits) is looked up in a direct-mapped cache of 4096
strings, the slot from its length and five sampled bytes, the bytes then
compared exactly; a hit returns the cached string, a miss makes the string
and replaces the slot's. Lossy, it keeps at most 4096 short strings alive.
A one-byte string comes from a table of all 256. Per kind of string, a
window of 256 probes of which more than half missed pauses probing for the
next 4096 strings, so unique strings mostly skip it — and so do more
distinct ones than the cache holds: tilemap's A* keys (grid coordinates,
hits and misses interleaved) never set off the first rule, 64 misses in a
row, and ran 5% slower (0.188 → 0.197 s wall) until this one. Cold sections: `build` 21.4 → 10.6 ms, `gmatch` 22.5
→ 14.4 (lua5.5 13.8, 12.8); words kept from `gmatch`, cold 31 → 12.4 ms;
1M lookups with freshly built keys 34.8 → 28.1; a `s:sub(i, i)` loop over
1.1 MB 45 → 37.7 cold, 17.1 → 16.7 warm; bench/strings.lua 0.074 → 0.066 s
(median of 7, wall), hashtab 0.078 → 0.073, closures 0.054 → 0.051. It
costs where strings repeat but die at once, warm: 1M repeated short `..`
results 14.7 → 20.9 ms, a fresh string `==` a constant 17.8 → 26.3 — a
probe costs more than V8's allocation (see "Short `..` results built in a
scratch array" below); and a little where they don't repeat:
1M unique short strings 18.4 → 19.9, `tostring(i)` 15.4 → 17.5. Measured
against it: probing every string (unique 18.4 → 31.5, `tostring(i)` → 26.3),
the slot from the FNV hash (a repeated 17-byte `..` 13.1 → 18.2 ms: the
hash is a chain of multiplies through every byte), caching only `sub` and
captures (bench/strings.lua −7% instead of −18%: `build` is `..` results).

**Lazy strings for long concatenations** (item 2 of the 2026-10-09 list;
[note 25](design/25-string-ropes.md)). `acc = acc .. x` is quadratic in
lua5.5 too, but here each step's copy also lands in fresh, zero-filled
nursery memory (WasmGC has no uninitialized allocation): 20,000 10 KB
`array.new` + `array.copy` take 7.7 ms optimized, 1.0 of it the copies, and
49 ms on Liftoff, where `array.new` fills a byte at a time; past 128 KB it
was 5–9× slower than lua5.5. Now a `..` result of 128 bytes or more is lazy
— a node over its operands, or, once a loop appends to a node it hasn't
read, a version of a growable append buffer whose latest version appends in
place — and is flattened into one array on the first read of its bytes
(`$str_bytes`, which all 63 byte reads go through; `#s` reads `$len`). The
concat section 11.1 → 1.3 ms (lua5.5 3.5), 1M small appends 21 ms (lua5.5
12.9 s), bench/strings.lua 0.087 → 0.078 s (median of 11, wall). Measured
against it: nodes only (64 bytes kept per small append; 1M of them left a
67 MB heap, ~95 of 130 ms in the scavenger) and nodes merging short appends
into the last leaf (35.7 ms for the 1M appends, simpler, faster for 1 KB
pieces). `$str_bytes` in every inlined caller cost `s:byte(i)` 15% of its
inlining budget until `$as_int_co` took a small-integer fast path (`s:byte`
23.4 → 17.2 ms, `s:sub` 17.3 → 14.2).

**Results built in one allocation** (item 1 of the 2026-10-09 list). A builder result
(`string.format`, `gsub`, `table.concat`) used to start in a fresh `$Builder`
(a struct and a 32-byte array), double its array as it grew (each a fresh,
zero-filled copy) and copy it once more to the exact size in
`$builder_finish`: 4–6 allocations for a short `string.format` result, ~2.6
MB of doublings plus a 1.3 MB trim for tconcat's result. Now `table.concat`
over a table without a metatable whose range sits in the array part
(`$tab_concat_arr`) sums the pieces' lengths, allocates once and writes each
piece, integers in place; anything else (a float, a hole, the hash part, a
metatable) takes the general path. The builder users take one reused
builder (`$builder_take` / `$builder_give`; a nested call — a `__tostring`
under `%s`, a `gsub` callback — finds it taken and makes its own, and one
grown past 64 KB isn't kept), `$fmt_int` / `$fmt_fixed` write digits into a
shared scratch array instead of a fresh one per conversion, and a `gsub`
that matched nothing returns its subject, as lua5.5 does. Warm, by the wall
clock (ms, lua5.5 in brackets): `table.concat` of 200k strings 3.6 → 1.7
(2.1), of 200k integers 5.9 → 3.3 (11.4), of 10 strings 100k times 14.5 →
7.5 (13.9); `string.format` 100k–200k times 8–15% faster. `gsub` is
unchanged: its time is the matcher, the argument arrays and the capture
array it allocates per call. bench/strings.lua 0.092 → 0.081 s (median of
15, wall), `TIME` 0.152 → 0.136. Compare sections by their sum: with less
garbage from `table.concat` the collections land elsewhere — in
`strings_warm.lua` a scavenge and a mark-compact move into `gmatch` and
`gsub`, whose warm times rise 2.6 and 0.9 ms. Its warm sections sum to the
same (48.5 against 48.7 ms, best of five each); its first run drops 86.8 →
79.4.

**Inline array-part paths** (was item 1). V8 inlines callees into a function
only until it has grown by a budget (about 5000 wire bytes, and 1.1× its own
size past that), so a big function — particles' outlined frame loop, 5049
bytes — kept its hottest table reads as calls ("not enough inlining budget"
in `INLINING=ol_2`). Each integer-key read and write now probes the array part
inline — table test, `1..#array part`, a hole or non-float value to the
helper, `$g_fmark` → the f64 storage, a small int classified on the spot — and
calls the helper only on a miss (src/codegen/arrays.c). particles 0.68 →
0.46 s, fannkuch 0.45 → 0.34, nbody_arr 0.35 → 0.24, binarytrees 0.17 → 0.15;
more than `--wasm-inlining-budget=50000` gave (0.60 on particles). Modules
grow ~150 bytes per site (+1% over the e2e fixtures, +29% on nbody_arr);
dropping the inline small-int case costs fannkuch 6%.

**`..` writes integer digits in place** (item 2). `$concat_piece` /
`$concat_put` size an integer operand with `$int_len` and write it into the
result with `$int_write`, instead of allocating its digits first. strings
0.184 → 0.156 s.

**Int boxes** (item 2). A captured local that only ever holds integers lives
in an `$IBox` — a `$Box` subtype with a raw i64 — instead of a `$Box` holding
a `$LuaInt` from 2^30 up (analysis.c, "Int boxes": every store, in its own
function or a closure's, must be one int-typed value, under both parameter
seedings a body is emitted with). Signature inference reads the boxes, so a
function returning one returns an i64; the two alternate until the set
settles. 6M calls of hashtab's `rnd()`: 67 → 18 ms (lua5.5: 94). tilemap
0.28 → 0.26, hashtab 0.147 → 0.142.

**String methods and builtin fast entries** (was item 4). The method cache
takes string receivers: the string metatable and the string library play
the metatable and the class, and the entry has no receiver shape, so a table
never matches it. Builtins can have a `$LuaFn1` fast entry of their own
(`<name>_f`, listed in src/builtins.c) instead of `$fast_adapter`'s two
arrays per call: the string functions byte/sub/len/char/upper/lower/rep,
math floor/ceil/abs/sqrt/sin/cos/min/max, type, tostring, setmetatable and
table.insert's append. `s:byte(i)` 49.6 → 19.2 ms (lua5.5 32.6),
`setmetatable` 20 → 12, `math.max` 25 → 15. Fixed on the way: an explicit
nil optional argument is absent (`s:byte(nil)`, `s:sub(2, nil)`,
`s:rep(2, nil)`), positions past 2^31 clamp instead of wrapping, and
`table.insert(t, v)` honours `__len` / `__newindex`. `math.sin` stays at
34 ms against 24: the wasm→JS call dominates (importing `Math.sin` directly
saves 10–20%).

**List constructors in one array.** `{v1, ..., vn}` (positional values, no
multi-value tail) evaluates its values into one `array.new_fixed` that
becomes the array part (`$tab_new_arr`), instead of `$tab_set_ik` per value
through `$arr_append` / `$arr_ensure`. Those two also crowded `$tab_new` out
of V8's inlining budget in binarytrees' `BottomUpTree`, where the choice
then flipped with function indices (an unrelated prelude change cost 8%).
binarytrees 0.159 → 0.121 s (wall 0.116 → 0.086), tilemap 0.27 → 0.24.

**The generic for without the call protocol** (was item 5, and item 8's
iterator bullet). A generic for with one or two variables picks a mode once
(`$for_gen_mode`): over `ipairs` it counts the index itself and reads `t[i]`
through the inline array probe; over `next` (what `pairs` returns) it
carries a position into the array part and then the hash part
(`$next_step`) instead of looking the key up again each step — the same
entries in the same order, since clearing fields keeps positions and adding
one mid-traversal is undefined in Lua. Any other iterator is called; with one
variable through its fast entry, which gmatch's iterator now has (its
capture buffer is reused across calls instead of allocated per match).
`iter.lua`: ipairs 18.8 → 4.1 ms (a numeric for: 4.3), pairs over an array
17.5 → 4.5, over a hash 40.2 → 6.3 (lua5.5: 25, 23, 66); strings' warm
`gmatch` 31.9 → 14.5 ms (lua5.5 13.7). Fixed on the way: `pairs` honours
`__pairs` (its first four results), and `ipairs` indexes any value as
`lua_geti` does (`ipairs("abc")` yields nothing).

**Array append and `#t`** (was item 7). `t[#t + 1] = v` used to be
`$lua_tabset(t, $lua_add($lua_len(t), 1), v)`, all boxed. Now `#x` is an
opaque number to the maybe-typed lowering — read inline (the array part's
length) for a table with no metatable and no hash keys — so `#t + 1` lowers,
and a store whose key is a lowered tree takes the cell-keyed path. A key
spelled `#t + 1` also appends inline when the table has no metatable, no
hash keys to absorb and room in its array; other integer-key stores leave
the append to `$lua_tabset_ik_miss`, which does the same before the full
path (an inline append at every store site cost fannkuch 4.5%). `$tab_len`
and `$arr_append` no longer probe the hash part for key `#t + 1` when the
table has no hash keys. `ops.lua`: `t[#t + 1] = i` 28.2 → 7.7 ms (lua5.5
14.6), `t[i] = i` 11.6 → 6.4 (5.8); closures 0.083 → 0.069 s.

**Run-once outlining, wider** (was item 8; [note 24](design/24-run-once-loops.md)).
A function handed to `pcall` / `xpcall`, a global `function main() ... end`
defined and called once (in a globally closed program), and a local function
called once from any run-once body (not only the main chunk) now run once,
so their loops are outlined: a 20M-iteration loop inside
`pcall(function() ... end)` or `main()` 0.124 → 0.063 s. A numeric for
directly inside an outlined numeric for with few constant iterations can
continue in a function of its own when it has more than a budget left: the
first of six frames around a 2M-iteration loop 12.6 → 7.6 ms (later frames
6.4). Splitting every inner loop cost fannkuch / particles 2% and up to 13%
module size, so it is limited to that shape.

**The hash part** (was item 6). Kept its layout — an index of positions
over the shape's keys and the table's values — rather than reference Lua's
node array (key, value, chain): a record's keys live in its `$Shape`, shared
by every table built alike and the basis of the inline caches
([note 23](design/23-table-shapes.md)), which an interleaved node array
can't share. Measured against lua5.5 it was already level or ahead
(`ops.lua`: string keys 9 against 27 ms, sparse integer keys 18 against 18;
hashtab faster by the wall clock), with rebuilds at 6% and lookups ~10% of
hashtab's profile. Two cheap fixes instead: the collision probe compares a
small integer, table, boolean or function key by identity alone (stored
integer keys are normalized, so only a wide integer or a float needs the
value compare), and `$lua_hash` reaches table keys before the number tests.
Sparse integer keys 18.2 → 17.1 ms, hashtab 0.083 → 0.080 s wall.

**Warm-up, measured by the wall clock** (was item 3). bench.sh reports wall
time next to `TIME`: much of what read as warm-up cost on the short
benchmarks was V8's helper threads (strings `TIME` 0.16, wall 0.09; hashtab
0.145 and 0.091 — faster than lua5.5's 0.096; closures 0.094 and 0.066). A
larger young generation is no general cure, in wall time: with
`--min-semi-space-size=16` / `64` hashtab 0.093 → 0.080 / 0.075, but strings
0.095 → 0.095 / 0.106 and closures 0.063 → 0.070 / 0.083. Heap flags can't be
set from inside the host anyway; an embedder that knows its workload can.

Maybe-typed locals ([note 22](design/22-maybe-typed-locals.md)), table shapes
and inline caches ([note 23](design/23-table-shapes.md)), run-once loop
outlining ([note 24](design/24-run-once-loops.md)), the fast/slow helper splits
and what V8 inlines ([lessons](lessons.md)).
