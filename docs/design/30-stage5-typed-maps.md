# 30. Stage 5 — Specialized Primitive-Keyed Hash Maps (WasmGC)

This note specifies the design and invariants for Stage 5 of
[`../luajit-plan.md`](../luajit-plan.md): replacing the general
`$LuaTable -> $Shape -> $idx -> $keys -> $vals` hash indirection with
specialized primitive-keyed hash maps (`$IMap` and `$SMap`) stored directly in
`$LuaTable.$shape` (zero extra fields on `$LuaTable`), paired with inlined
unboxed codegen access paths.

## Motivation (Measured Profile)

Wall-clock phase breakdown at Stage 4 (`c9cfa6b`):

- **`hashtab`** (76.9 ms vs `lua5.5` 103.4 ms):
  - Sparse integer dictionary `t` (`300k` insert + `600k` get + `300k` delete + `pairs`):
    **44.7 ms** (58% of total runtime: 15.4 ms insert, 18.7 ms get, 8.9 ms delete, 1.7 ms pairs).
  - Each lookup previously ran 8 nested calls (`$lua_index_ik_slow -> $make_int ->
    $tab_get -> $tab_get_raw -> $as_arr_key -> $tab_get_hash -> $tab_find ->
    $tab_index_lookup -> $lua_hash -> $tab_index_lookup_h -> $hval`) and chased
    3–4 separate GC objects (`$LuaTable -> $Shape -> $idx[h] -> $keys[pos] -> $vals[pos]`)
    with boxed `i31ref`/`$LuaInt` keys and values plus pointer write barriers.
  - *Note on LuaJIT's 0.030s `hashtab` time:* LuaJIT is Lua 5.1 (all numbers
    are 53-bit doubles). In `bench/hashtab.lua`, `(seed * 1103515245 + 12345) % 2147483648`
    exceeds 53 bits and collapses to a tiny cycle: `luajit` produces `600000 685`
    (~685 live keys, 100% L1-resident), whereas `lua5.5` and `lua2wasm` execute
    exact 64-bit Lua 5.5 integer arithmetic and produce `154954 192149` (259,182
    distinct keys across 524,288 DRAM slots).
- **`tilemap`** (148.9 ms vs LuaJIT 125–128 ms):
  - `astar` creates `g` (`string -> int`) and `closed` (`string -> true`) 40 times.
  - Because `g` and `closed` previously started on `$g_root_shape`, the first 32
    distinct string keys of every `astar` call walked `$shape_child` (allocating
    64 immutable `$Shape`s and rehashing >1,000 keys per call) before transitioning
    to a private dictionary shape, then paid `$Shape -> $idx -> $keys -> $vals`
    and boxing on every lookup/store.
- **`strings`** (45.7 ms vs LuaJIT 37.1 ms):
  - `freq[w] = (freq[w] or 0) + 1` runs 200,000 string-keyed reads and writes.

## Design

### 1. Zero-Bloat `$Shape`-Subtype Storage (`$own = 2 / 3`)

Early experiments showed that adding even two fields (`$hkind`, `$hmap`) to
`$LuaTable` regressed short-lived non-dictionary tables (`tilemap`'s `flood`
`+11.4 ms` across 500k `{x+1, y}` tables; `hashtab`'s `obj_ins` `+3.6 ms` across
100k `{i}` tables).

Instead, `$Shape` is opened as `(sub (struct ...))` and both `$IMap` and `$SMap`
are `(sub final $Shape (struct ...))` subtypes stored directly in
`$LuaTable.$shape`, discriminated by `$LuaTable.$own`:

- `$own = 0`: shared `$Shape`
- `$own = 1`: private (owned) `$Shape`
- `$own = 2`: `$IMap` (integer-keyed flat open-addressed map)
- `$own = 3`: `$SMap` (string-keyed dense compact hash map)

`$LuaTable` and `$LuaLayout` add **0 fields / 0 bytes**.

#### Inline-Cache Safety Invariant

Every `$IMap` and `$SMap` initializes its inherited `$Shape` header fields to
`$keys = $g_empty_tarr`, `$idx = $g_empty_iarr` (length 1, `[0]`), `$mask = 0`,
`$n = 0`, `$used = 0`:

- `$tab_find_str` returns `-1` in one instruction without out-of-bounds indexing,
  so `$ic_fill` never caches an `$IMap`/`$SMap` in `$IC`.
- `$xic_fill` and `$lua_method_ic_miss` both skip caching whenever `$own != 0`
  (which includes `2` and `3`).
- Consequently, `$IMap` and `$SMap` **never appear in any `$IC`, `$XIC`, or
  `$MIC`**, leaving all inline-cached record/method fast paths completely
  unchanged.

### 2. Compact 32-Bit-First `$IMap` (`$own = 2`)

`$IMap` is a flat open-addressed map storing keys and values directly in
hash-slot order, guarded by a 1-byte-per-slot control array
`$state : (array (mut i8))` (`0 = EMPTY`, `1 = TOMBSTONE`,
`0x80 | ((h >> 25) & 0x7f) = LIVE`):

```wat
(type $IMap (sub final $Shape (struct
  ;; 7 inherited $Shape header fields ($n = 0, $mask = 0, $idx = [0])
  ...
  (field $state   (mut (ref $LuaArr)))        ;; 1 byte/slot: 0 empty, 1 tomb, 128..255 tag
  (field $k32     (mut (ref null $IArr)))     ;; compact 32-bit keys (k64 == 0)
  (field $mkeys   (mut (ref null $I64Arr)))   ;; 64-bit keys (k64 == 1)
  (field $i32vals (mut (ref null $IArr)))     ;; vkind == 5 (VK_I32)
  (field $ivals   (mut (ref null $I64Arr)))   ;; vkind == 1 (VK_I64)
  (field $fvals   (mut (ref null $FArr)))     ;; vkind == 2 (VK_FLOAT)
  (field $avals   (mut (ref null $TArr)))     ;; vkind == 0 (VK_ANY)
  (field $mmask   (mut i32))
  (field $live    (mut i32))
  (field $vkind   (mut i32))                  ;; 0=ANY, 1=I64, 2=FLOAT, 4=EMPTY, 5=I32
  (field $k64     (mut i32)))))               ;; 0=32-bit keys, 1=64-bit keys
```

- **Zero pointer arrays** in primitive value kinds (`VK_I32`, `VK_I64`, `VK_FLOAT`):
  zero GC write barriers and ~0.03 ms V8 Scavenge time even at 524,288 slots.
- **Compact 32-bit storage first**: starts with `$k32 : $IArr` and `VK_I32`
  (`$i32vals : $IArr`), halving memory footprint (4.7 MB vs 8.9 MB at 524,288
  slots) and widening in place (`$imap_widen_keys`, `$imap_i32_to_i64`) if any
  key or value exceeds signed `i32`.
- **Hash invariance across widening**: `$imap_hash(k)` hashes
  `low32(k) ^ high32(k)` through Wellons' `lowbias32`. For any `i32 x`,
  `x ^ (x >>s 31) == wrap(sext(x)) ^ wrap(sext(x) >>u 32)`, so widening
  `$k32 -> $mkeys` preserves every hash, tag, and slot index in place without
  rehashing or moving entries.
- **Load factor & churn bound**: rehashes at 75% (`(used + 1) * 4 >= cap * 3`)
  to `next_pow2(max(8, 2 * (live + 1)))` (`cap > 16,777,216` throws
  `"table overflow"`), bounding tombstones under sliding-window churn.

### 3. Dense Compact `$SMap` (`$own = 3`)

Early sparse `$SMap` measurements revealed a generational GC bottleneck in V8:
a sparse `$StrCache` key array of 262,144 slots (~1 MB old-space large object)
takes hash-scattered pointer writes across every page and forces a 7.5 ms
Scavenge scan.

Using a Python-3.6-style **dense compact layout** eliminates both the scattered
write barriers and the rehash pointer traffic:

```wat
(type $SMap (sub final $Shape (struct
  ;; 7 inherited $Shape header fields ($n = 0, $mask = 0, $idx = [0])
  ...
  (field $sidx    (mut (ref $IArr)))          ;; primitive i32 index: 0=empty, <0=live, >0=tomb
  (field $mkeys   (mut (ref $StrCache)))      ;; dense keys [0..$sn), grown by array.copy
  (field $dead    (mut (ref null $LuaArr)))   ;; lazily allocated on first delete
  (field $i32vals (mut (ref null $IArr)))     ;; dense values, vkind == 5 (VK_I32)
  (field $ivals   (mut (ref null $I64Arr)))   ;; dense values, vkind == 1 (VK_I64)
  (field $fvals   (mut (ref null $FArr)))     ;; dense values, vkind == 2 (VK_FLOAT)
  (field $avals   (mut (ref null $TArr)))     ;; dense values, vkind == 0 (VK_ANY)
  (field $sn      (mut i32))                  ;; dense entry count
  (field $mmask   (mut i32))                  ;; $sidx capacity - 1
  (field $live    (mut i32))                  ;; live entries
  (field $sused   (mut i32))                  ;; occupied $sidx slots (live + tombstones)
  (field $vkind   (mut i32)))))               ;; 0=ANY, 1=I64, 2=FLOAT, 3=TRUE, 4=EMPTY, 5=I32
```

- **`$sidx` entry encoding**:
  - `0`: empty (stops probe chain).
  - `< 0` (bit 31 = 1): live — bits 25..30 carry a 6-bit hash tag
    `(h & 0x7e000000)`, bits 0..24 carry `pos + 1` (up to 33.5M entries).
  - `> 0` (bit 31 = 0, non-zero): tombstone — retains the 6-bit tag and `pos + 1`
    so `next(t, k)` can still locate a key deleted mid-traversal while normal
    lookups reject it in the same single `((e ^ tag_live) & 0xfe000000) == 0` check.
- **Zero pointer writes during rehash (when `live == sn`)**: `$smap_rehash` only
  rebuilds the primitive `$sidx : $IArr` from `$mkeys[0..sn-1]` (0 write barriers).
  Growing `$mkeys` uses a single bulk `array.copy $StrCache`, cutting `hashtab`'s
  `str_ins` scavenge pause from 7.5 ms to 1.8 ms.
- **`VK_TRUE = 3`**: represents string sets (`closed[ck] = true` in `tilemap` A*)
  with **no value array allocated at all**.
- **O(1) dense `pairs`/`next` step**: when `$dead == null` (no deletions),
  `$next_step` indexes `$mkeys[i]` directly with no scanning loop.

### 4. Birth, Promotion, and One-Way Demotion

- **`$IMap` birth**: On a non-nil store of an integer (or normalized integral
  float) key that misses the array part when `own == 0 && shape.n == 0`.
- **`$SMap` birth**:
  1. *Static birth hint (`$tab_new_smap`)*: `layout_is_smap_ctor` (`layout.c`)
     marks empty `{}` constructors that receive computed string key writes
     (`st->dynstr != 0 && st->n_fields == 0`). Codegen emits `(call $tab_new_smap)`,
     skipping all 32 `$shape_child` transitions. Because `$SMap` is a full
     `$LuaTable` with automatic demotion, this hint is unconditionally sound
     even if the table escapes.
  2. *Runtime promotion*: When a non-layout shared-shape table reaches
     `$shape_share_max` (32) string keys in `$tab_insert_new`, it promotes its
     live entries into `$SMap` (`$smap_promote_from_shape`).
- **One-way key demotion (`$imap_demote`, `$smap_demote`)**:
  - Triggered only on a **non-nil** hash-part write of a mismatched key kind
    (non-integer key into `$IMap`, or non-string hash-part key into `$SMap`).
  - Reads of mismatched keys return `nil` without demoting; deletions (`nil`
    writes) of mismatched keys are no-ops without demoting (after `nil`/`NaN`
    key checks).
  - Demotion copies all live entries into a private `$Shape` (`$own = 1`),
    preventing oscillation.

### 5. Lua 5.5 Semantic Invariants

1. **Integer/float key equivalence**: `$tab_set` and `$tab_get_raw` normalize
   integral floats in `[-2^63, 2^63)` via `$as_arr_key` (`t[1.0] == t[1]`,
   `t[-0.0] == t[0]`, `t[-2^63] == t[math.mininteger]`). Non-integral (`0.5`)
   and out-of-range (`2^63`) floats fail `$as_arr_key` and demote `$IMap` on
   non-nil write.
2. **`nil` and `NaN` keys**: Checked before any `$own` dispatch in `$tab_set`,
   always raising `"table index is nil"` / `"table index is NaN"`.
3. **Array part coexistence & `#t`**:
   - Keys `1..alen` always live in the array part.
   - `$SMap` holds only string keys, so `#t`, `$arr_append`, and
     `$arr_append_blocked` never need to search `$SMap`.
   - `$IMap` may hold integer keys `> alen`, so `$tab_len`, `emit_len_cell`,
     `$arr_append`, `$arr_append_blocked`, `$tab_set_arr_f`, and `$tab_set_arr_i`
     account for `own == 2`; `$lua_tabset_ik_{i,f}` reload `$own` after
     `$tab_set_arr_{i,f}` in case `$arr_append -> $tab_demote` created `$IMap`.
4. **`pairs` / `next` & deletion mid-traversal**:
   - `$IMap` tombstones preserve `$k32`/`$mkeys` at deleted slots; `$SMap`
     tombstones clear bit 31 of `$sidx[slot]` while keeping `$mkeys[pos]` intact
     until rehash (which only runs on insert, undefined during `next` in Lua).
   - Never-inserted keys still raise `"invalid key to 'next'"`.
5. **Metatables**: `$lua_index*` and `$lua_tabset*` preserve exact `__index` and
   `__newindex` semantics (including present `false` values suppressing `__index`
   and present keys suppressing `__newindex`).
6. **DCE**: `$tab_bootstrap_set` remains independent of `$IMap`/`$SMap` so
   read-only programs tree-shake all map write helpers.

### 6. Inlined Unboxed Codegen Access Paths

To minimize V8 Liftoff tier-up latency and eliminate boxing/unboxing around
specialized maps:

- **`$lua_index_ik_truthy(tv, k: i64, line) -> i32`** and
  **`$lua_index_truthy(tv, k, line) -> i32`** (`emit_truthy` on `EXPR_INDEX`):
  inlined leaf probes returning `1` immediately on primitive `vkind` hits.
- **`$lua_tabset_ik_nil(tv, k: i64)`** (`emit_assign` on `t[<int>] = nil`):
  direct `$imap_del` fast path bypassing array-part checks when `k > alen`.
- **`$lua_index_cell(tv, k, line) -> (i32, i64, f64, anyref)`** (`emit_maybe` on
  dynamic-key `EXPR_INDEX`): inlined dense `$SMap` probe returning raw `i64`/`f64`.
- **`$lua_tabset_i(tv, k, iv: i64)`** and **`$lua_tabset_f(tv, k, fv: f64)`**
  (`emit_assign` on dynamic-key `t[k] = <int|float>`): inlined dense `$SMap`
  `VK_I32` upsert storing directly into `$i32vals` with zero boxing.

## Verification

- Diff fixture `tests/diff/cases/typed_map_spec.lua` (golden from `lua5.5`) and
  codegen unit test `/codegen/typed_maps` in `tests/test_codegen.c`.
- Existing stress suites `hash_churn.lua`, `hash_key_spread.lua`, `array_holes.lua`,
  `table_edges.lua`, `table_update_after_demote.lua`, and all 622 `ctest` tests
  across default, `-O0`, `--loop-chunk=1`, `--check-proofs`, `--spec-fail`, and
  `test_freestanding`.
