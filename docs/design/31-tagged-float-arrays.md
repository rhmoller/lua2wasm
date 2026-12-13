# 31. Integers in dense float array parts

Status: accepted 2026-12-13.

## Problem

A dense float array part (`$akind == 1`, `$farr`) can hold only floats. One
integer store demotes the table to the mixed part (`$akind == 0`): boxed
`$TArr` slots, floats behind `$g_fmark`, so every read is a slot load, a type
test and a second load, and every float store checks the marker.

Design note 27 avoids demotion by promoting integer stores to floats when no
consumer can observe the integer subtype. The rule has to treat `+`, `-`,
`*` with a non-float operand as observing, because integer sums are exact up
to 2^63 and float sums only up to 2^53. That blocks the most common Lua
idiom of all, an accumulator started at `0`:

- `bench/particles.lua`: `local cx = 0; ... cx = cx + px[id]` keeps `px`
  and `py` mixed, and `py[id] = y` with `y = 600` keeps a mixed store in the
  hot loop. Measured with the constants written as floats: 0.159 -> 0.120 s.
- `bench/spectralnorm.lua`: `vBv = vBv + ui*vi` keeps `u` (born from
  `u[i] = 1`) an integer array, so the first `Av(u, ...)` call, 1M of the
  benchmark's 40M inner iterations, runs in the generic fallback (17% of
  the profile). With `u[i] = 1.0`: 0.043 -> 0.037 s.

No static rule can be sound here without bounding how many additions an
accumulator sees.

## Design

Let `$farr` hold integers too, as NaN-boxed values the arithmetic never
produces. The integer subtype is never lost, so no observability argument is
needed.

- **Encoding**: an integer `v` with `-2^49 <= v < 2^49` is stored as the
  f64 whose bits are `0x7FF4000000000000 | (v + 2^49)`. The top 14 bits
  `0x1FFD` make it a positive *signalling* NaN with bit 50 set. Helpers live
  in `runtime/prelude/tables.wat`: `$ftag_fits`, `$ftag_enc`, `$ftag_is`
  (`bits >> 50 == 0x1FFD`), `$ftag_dec`, `$fslot_val` (slot -> Lua value)
  and `$fslot_num` (slot -> f64, for consumers that convert anyway).
- **No float collides**: Wasm arithmetic only produces quiet NaNs, and
  `f64.promote_f32` quiets too. The one source of arbitrary NaN bits is
  `string.unpack` of `d`/`n`. It sets the quiet bit of a signalling NaN
  that would collide. NaN payloads are not part of Lua's semantics, and only
  `string.pack` of the same value could show the change. Locals, array
  fields, calls and `f64.reinterpret` preserve bits.
- **Stores**:
  - an integer that fits, written to `$akind == 1`, is stored encoded;
  - a float written to `$akind == 2` converts the part to `$akind == 1`
    (`$arr_int_to_float`) when every integer fits;
  - otherwise the part demotes as before.
  - `$arr_demote_to_mixed` decodes the tags back into `$make_int` slots.
- **Promotion**: `$tab_try_promote_f`, which a loop's float hoist calls on a
  table that is not `$akind == 1`, also accepts an int part and fitting
  integers in a mixed part.
- **Reads**:
  - every reader of an `$akind == 1` slot checks `f != f` before using it;
    one compare, predictable;
  - a NaN goes to `$fslot_val` or `$fslot_num`;
  - a strict float read (a speculated float the loop must not convert) fails
    its speculation on a tag;
  - a lenient one (an arithmetic operand that becomes a float anyway)
    converts, which is exact because `|v| < 2^49`.
- **Codegen**:
  - a hoisted float read (`emit_spec_probe`) skips the check when every
    allocation site the table can be is pure float by the layout analysis
    (`layout_elems_dense == 1` with no integer element);
  - the mixed int+float hoist (`dense == 3`, `akind 3`) becomes the float
    hoist (`akind 1`), since such a table is now dense at runtime;
  - hoisted integer stores into it are encoded in place.
- **`table.sort` with an integer comparator** stays on `$akind == 2`; it
  also sorts an all-integer mixed part through a copy (`$arr_ints_snapshot`).
- **The tag flag**: a part that may hold a tag says so with `$iarr` set to
  the shared empty `$g_ftag_mark`. `$iarr` means nothing to an
  `$akind == 1` part otherwise, and every reader of it checks for
  `$akind == 2` first. Every writer of a tag sets the flag. It is sticky:
  `$tab_ftag_clear` scans the part and clears it when no tag is left. A
  hoist that is redone every iteration (`per_iter`, nbody_arr's
  `local bj = bodies[j]`) checks the flag instead of every element:
  - a set flag triggers the scan;
  - a tag that is still there fails the speculation;
  - its reads then skip the check (`HoistArr.ftag_guard`, which sets
    `no_ints`);
  - a store that would tag an integer into such a hoist takes the slow
    path and invalidates the hoist.

  A hoist done once at loop entry keeps the per-element check: particles'
  `px`/`py` hold tags for good, and without the check its loops would run
  generic. A field of its own for the flag made every table bigger and cost
  hashtab 10% (GC time doubled). The check per element costs spectralnorm
  about 2.5% (measured by deleting it from the WAT).

## As built (2026-12)

Wall clock, best of 7 alternating A/B against `1a596eb`:
- particles 0.175 -> 0.123 s (LuaJIT 0.102). Its `px`/`py` start as
  integer zeros and get `y = 600` stores. They were mixed (`akind 3` hoist,
  `$FMark` test per read) and are now dense floats with tags. Its depth sort
  had fallen back to generic `qsort` because `depth` is a mixed all-integer
  part; it now sorts through `$arr_ints_snapshot` (0.174 -> 0.160 of the
  total).
- spectralnorm 0.043 -> 0.039 (LuaJIT 0.033). Not the tags themselves:
  every `local a = 0` accumulator entered its float version as an integer,
  so each outer iteration took one generic iteration (`fv_3`, 20000 calls,
  8% of the profile). A float version now converts such a local on entry.
  The condition: the loop body starts `a = <expr>` that reads `a` only as an
  operand arithmetic converts anyway (`fv_conv_slot` in stmt.c). The other
  operand must not be a lenient read, since in `a + x[j]` with both integers
  Lua adds integers. `$fvc_<depth>` is cleared after that statement, and
  every way out of the version with it still set (no iteration, a check
  that failed first) makes `a` an integer again. Diff case
  `float_version_int_entry`.
- nbody_arr 0.045 -> 0.044 (LuaJIT 0.034). Body 1 is `{0,0,0,...}`, which
  promotes with tags; the flag guard keeps its per-iteration hoist free of
  element checks (with them it lost 10%).
- A promoted constructor site (note 27) counts as float-only for
  `no_ints`, since every integer is converted when it is stored.
- The rest within noise (binarytrees, closures, entities, hashtab, tilemap,
  vectors +-3%).

## Invariants

1. A tag appears only in `$farr` of an `$akind == 1` part, never in the
   `$farr` behind `$g_fmark` slots of a mixed part, never in `$fvals`.
2. No Lua float value has tag bits.
3. Every read of an `$akind == 1` slot does one of three things: checks for
   a tag, reads a table that the layout analysis proves never stores an
   integer, or reads through a per-iteration hoist whose guard found the
   flag clear.
4. A part holding a tag has its flag set (`$iarr == $g_ftag_mark`).

## Testing

- `tests/diff/cases/float_array_ints.lua` covers:
  - integers written into float parts and floats into int parts;
  - the range edges `+-2^49` and values past them (`math.maxinteger`);
  - `math.type` of every element afterwards;
  - `next`, `ipairs`, `table.insert`/`remove`/`move`/`sort`/`concat`/`unpack`
    on tagged parts;
  - interior nils and demotion;
  - hoisted loops reading and writing tagged slots;
  - an accumulator over a tagged array with sums past 2^53;
  - `string.unpack` of a colliding signalling NaN;
  - per-iteration hoists over rows that start with integers, and a loop that
    stores an integer back into one (the flag guard).
- The usual four modes plus `--spec-fail`; `--check-proofs` verifies hoisted
  float reads of slots that a tag may occupy.
