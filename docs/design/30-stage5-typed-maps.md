# 30. Stage 5 — Specialized Primitive-Keyed Hash Maps (WasmGC)

This note specifies the design and invariants for Stage 5 of
[`../luajit-plan.md`](../luajit-plan.md): replacing the general
`$LuaTable -> $Shape -> $idx -> $keys -> $vals` hash indirection with flat
open-addressed primitive-keyed hash maps (`$IMap` and `$SMap`) inside
`$LuaTable`, paired with unboxed codegen access paths.

## Motivation (Measured Profile)

Wall-clock phase breakdown against LuaJIT at Stage 4 (`c9cfa6b`):

- **`hashtab`** (76.9 ms vs LuaJIT 30.6 ms):
  - Sparse integer dictionary `t` (`300k` insert + `600k` get + `300k` delete + `pairs`):
    **44.7 ms vs LuaJIT 5.9 ms** (58% of total runtime, 84% of the gap).
  - Each lookup currently runs 8 nested calls (`$lua_index_ik_slow -> $make_int ->
    $tab_get -> $tab_get_raw -> $as_arr_key -> $tab_get_hash -> $tab_find ->
    $tab_index_lookup -> $lua_hash -> $tab_index_lookup_h -> $hval`) and chases
    3–4 separate GC objects (`$LuaTable -> $Shape -> $idx[h] -> $keys[pos] -> $vals[pos]`)
    with boxed `i31ref`/`$LuaInt` keys and values plus pointer write barriers.
  - String dictionary `s`: 10.0 ms insert + 6.6 ms get (of which ~4.5 ms is hash ops).
- **`tilemap`** (148.9 ms vs LuaJIT 128.6 ms):
  - `astar` creates `g` (`string -> int`) and `closed` (`string -> true`) 40 times.
  - Because `g` and `closed` start on `$g_root_shape`, the first 32 distinct
    string keys of every `astar` call walk `$shape_child` (allocating 64
    immutable `$Shape`s and rehashing >1,000 keys per call) before transitioning
    to a private dictionary shape, then pay `$Shape -> $idx -> $keys -> $vals`
    and boxing on every lookup/store.
- **`strings`** (45.7 ms vs LuaJIT 37.1 ms):
  - `freq[w] = (freq[w] or 0) + 1` runs 200,000 string-keyed reads and writes
    with boxed `$lua_index` + `$unbox_num` + `$lua_tabset`.

## Design

### 1. Runtime-Adaptive `$HMap` on `$LuaTable`

Rather than replacing `$LuaTable` with an incompatible struct subtype (which
would break or require demotion on escape, `pairs`/`next`, `rawget`/`rawset`,
`setmetatable`, or helper functions), specialized hash parts live directly on
`$LuaTable` (mirroring Stage 2's `$akind` for dense arrays):

```wat
(type $HMap (sub (struct)))

;; On $LuaTable and $LuaLayout:
(field $hkind (mut i32))             ;; 0=HK_SHAPE, 1=HK_IMAP, 2=HK_SMAP, 3=HK_GENERIC
(field $hmap  (mut (ref null $HMap)))
```

Slim sealed `$LuaRecord` structs (Stage 4) do not inherit `$LuaTable` and pay
zero memory overhead.

#### Inline-Cache Safety Invariant (`$g_hmap_shape`)

Whenever `$hkind` is `1` (`HK_IMAP`) or `2` (`HK_SMAP`):

- `$LuaTable.$shape` is set to a dedicated empty sentinel **`$g_hmap_shape`** (`$n = 0`).
- `$LuaTable.$own` is set to **`1`**.

Because `$g_hmap_shape.$n == 0` and `$own == 1`:
- `$ic_fill` never caches `$g_hmap_shape` in `$IC` (`$tab_find_str` returns `-1`).
- `$xic_fill` and `$lua_method_ic_miss` both skip caching when `$own == 1`.
- Consequently `$g_hmap_shape` **never appears in any `$IC`, `$XIC`, or `$MIC`**,
  so every inline-cached record/method fast path stays completely unchanged and
  automatically falls through to its miss path if it ever sees a specialized map
  table (including one given a metatable).

### 2. Flat Open-Addressed Layouts (`$IMap` and `$SMap`)

Both maps store keys and values directly in **hash-slot order** (eliminating
`$Shape` and `$idx` indirection), guarded by a 1-byte-per-slot control array
`$state : (array (mut i8))`:

- `0` (`EMPTY`): slot never occupied since last rehash; ends probe chain.
- `1` (`TOMBSTONE`): deleted slot; skipped by normal lookups, reusable by
  inserts, **preserves `$keys[slot]` intact** so `next(t, k)` can resume past a
  key deleted mid-traversal.
- `0x80 | ((h >> 25) & 0x7f)` (`LIVE`, values `128..255`): live slot carrying a
  7-bit hash fingerprint.

A miss probes only `$state` (512 KB for 524,288 slots — L2/L3-resident) and
never touches `$keys` or values; a collision with another key is rejected in
`$state` 127/128 of the time without loading `$keys`.

#### `$IMap` (`HK_IMAP = 1`) — Integer-Keyed Flat Map

```wat
(type $IMap (sub final $HMap (struct
  (field $state (mut (ref $LuaArr)))
  (field $keys  (mut (ref $I64Arr)))
  (field $ivals (mut (ref null $I64Arr)))
  (field $fvals (mut (ref null $FArr)))
  (field $avals (mut (ref null $TArr)))
  (field $mask  (mut i32))
  (field $live  (mut i32))
  (field $used  (mut i32))
  (field $vkind (mut i32)))))   ;; 0=VK_ANY, 1=VK_INT, 2=VK_FLOAT, 4=VK_EMPTY
```

- Key hash: `$hash_mix(i32.wrap_i64(k) ^ i32.wrap_i64(k >> 32))` (Wellons'
  `lowbias32`, matching `$lua_hash`'s spread guarantees for `hash_key_spread.lua`).
- Value storage starts at `VK_EMPTY` (or directly at the first inserted value's
  kind) and demotes one-way to `VK_ANY` (`$TArr`) if a value of a different kind
  is stored, **without** leaving `HK_IMAP` or moving any slots.

#### `$SMap` (`HK_SMAP = 2`) — String-Keyed Flat Map

```wat
(type $SMap (sub final $HMap (struct
  (field $state (mut (ref $LuaArr)))
  (field $keys  (mut (ref $StrCache)))
  (field $ivals (mut (ref null $I64Arr)))
  (field $fvals (mut (ref null $FArr)))
  (field $avals (mut (ref null $TArr)))
  (field $mask  (mut i32))
  (field $live  (mut i32))
  (field $used  (mut i32))
  (field $vkind (mut i32)))))   ;; 0=VK_ANY, 1=VK_INT, 2=VK_FLOAT, 3=VK_TRUE, 4=VK_EMPTY
```

- Key hash: `$str_hash(k)` (cached FNV-1a on `$LuaString.$hash`).
- Key match on tag hit: `ref.eq(sk, k)` first, then `sk.$hash == h && $str_eq(sk, k)`.
- `VK_TRUE = 3` represents string sets (`closed[ck] = true`) with **no value
  array allocated at all**.

### 3. Birth, Rehashing, and One-Way Demotion

- **`HK_IMAP` birth**: On a non-nil store of an integer (or normalized integral
  float) key that misses the array part when `hkind == 0 && own == 0 && shape.n == 0`.
- **`HK_SMAP` birth**:
  1. *Static birth hint (`$tab_new_smap`)*: `layout.c` marks empty `{}`
     constructors that receive computed string key writes (`st->dynstr != 0 &&
     st->n_fields == 0`). Codegen emits `(call $tab_new_smap)`, starting in
     `HK_SMAP` (`cap = 8`, `vkind = VK_EMPTY`) and skipping all 32 `$shape_child`
     allocations. Because `$SMap` is a full `$LuaTable` with automatic demotion,
     this hint is unconditionally sound even if the table escapes.
  2. *Runtime promotion*: When a non-layout table with `hkind == 0 && own == 0`
     reaches `$shape_share_max` (32) string keys in `$tab_insert_new`, it
     promotes its 32 string entries into `$SMap` (choosing `VK_INT`/`VK_FLOAT`/
     `VK_TRUE`/`VK_ANY` from the existing values).
- **Load factor & churn bound**:
  - Rehash triggers when `(used + 1) * 2 >= cap` before inserting a fresh key.
  - New capacity is `next_pow2(max(8, 3 * (live + 1)))`, matching
    `$tab_index_rebuild` so sliding-window insert/delete churn (`hash_churn.lua`)
    stays O(1) amortized in time and space.
  - `cap > 16,777,216` throws `"table overflow"`.
- **One-way key demotion (`$imap_demote`, `$smap_demote`)**:
  - Triggered only on a **non-nil** hash-part write of a mismatched key kind
    (non-integer key into `HK_IMAP`, or non-string hash-part key into `HK_SMAP`).
  - Reads of mismatched keys return `nil` without demoting.
  - Deletions (`t[k] = nil`) of mismatched keys are no-ops without demoting
    (after `nil`/`NaN` key error checks).
  - Demotion copies all live entries into an owned `$Shape` + `$vals` and sets
    `hkind = 3` (`HK_GENERIC`), `hmap = null`, preventing oscillation.

### 4. Lua 5.5 Semantic Invariants

1. **Integer/float key equivalence**: `$tab_set` and `$tab_get_raw` normalize
   integral floats in `[-2^63, 2^63)` via `$as_arr_key` (`t[1.0] == t[1]`,
   `t[-0.0] == t[0]`, `t[-2^63] == t[math.mininteger]`). Non-integral floats
   (`0.5`) and out-of-range floats (`2^63`) fail `$as_arr_key` and demote
   `HK_IMAP` on non-nil write (or return `nil` on read).
2. **`nil` and `NaN` keys**: `$tab_set` checks `nil` and `NaN` keys before any
   `hkind` dispatch, always raising `"table index is nil"` / `"table index is NaN"`.
3. **Array part coexistence & `#t`**:
   - Keys `1..alen` always live in the array part.
   - `HK_SMAP` holds only string keys, so `#t`, `$arr_append`, and
     `$arr_append_blocked` never need to search `$SMap`.
   - `HK_IMAP` may hold integer keys `> alen`, so `$tab_len`, `emit_len_cell`,
     `$arr_append`, `$arr_append_blocked`, `$tab_set_arr_f`, and `$tab_set_arr_i`
     account for `hkind == 1` (preventing duplicate keys and preserving border
     semantics).
4. **`pairs` / `next` & deletion mid-traversal**:
   - `$next_step` walks array slots `0..alen-1`, then `$state` slots `0..cap-1`,
     yielding `LIVE` entries (`state[slot] >= 128`). Deleting the current key
     sets `state[slot] = 1` without moving any slots; `vkind` demotion keeps
     identical slot indices.
   - `$builtin_next(t, k)` searches `LIVE` slots first and falls back to the
     first matching `TOMBSTONE` slot (`state[slot] == 1` with matching
     `$keys[slot]`) so `t[k] = nil; next(t, k)` resumes from `slot + 1`, while
     never-inserted keys still raise `"invalid key to 'next'"`.
5. **Metatables**: `$lua_index*` and `$lua_tabset*` preserve exact `__index` and
   `__newindex` semantics (including firing `__newindex` only on absent keys).
6. **DCE**: `$tab_bootstrap_set` remains independent of `$IMap`/`$SMap` so
   read-only programs drop all map write helpers.

### 5. Unboxed Codegen Access Paths

To eliminate boxing/unboxing around flat maps:

- **`$lua_index_ik_truthy(tv, k: i64, line) -> i32`** and
  **`$lua_index_truthy(tv, k, line) -> i32`**: used by `emit_truthy` on
  `EXPR_INDEX` (`if t[k] then`, `if closed[ck] then`). On `VK_INT`/`VK_FLOAT`/
  `VK_TRUE`, a live key match returns `1` immediately without loading or boxing
  the value.
- **`$lua_index_cell(tv, k, line) -> (i32, i64, f64, anyref)`**: used by
  `emit_maybe` on dynamic-key `EXPR_INDEX` (`sum + s[k]`, `g[ck] + cost`,
  `freq[w] or 0`). Reads raw `i64`/`f64` straight from `$SMap`/`$IMap` without
  boxing + `$unbox_num`.
- **`$lua_tabset_i(tv, k, iv: i64)`** and **`$lua_tabset_f(tv, k, fv: f64)`**:
  used by `emit_assign` on dynamic-key `t[k] = <int|float>`, storing directly
  into `$SMap.$ivals`/`$fvals` with zero boxing and zero GC write barriers.

## Verification Plan

1. New diff fixture `tests/diff/cases/typed_map_spec.lua` (golden from `lua5.5`)
   covering:
   - Sparse int maps: insert, hit, miss, overwrite, delete, re-insert, truthy
     checks, `pairs`, direct `next(t, k)` including delete-mid-traversal and
     invalid-key errors.
   - Value-kind transitions: `VK_INT -> VK_ANY`, `VK_FLOAT -> VK_ANY`,
     `VK_TRUE -> VK_ANY`, `VK_EMPTY` delete-only.
   - Key demotion: `HK_IMAP -> HK_GENERIC` (string key, `0.5`, `2^63`, table
     key), `HK_SMAP -> HK_GENERIC` (int key, float key), verifying no demotion
     on mismatched reads or nil writes.
   - Float/int key equivalence (`1 == 1.0`, `0 == -0.0`, `math.mininteger == -2^63`),
     `nil`/`NaN` key error checks under `pcall`.
   - Array-part + `$IMap` / `$SMap` coexistence (`#t` border bridging into
     `$IMap`, `$arr_append` absorbing keys from `$IMap`, `t[k]=nil` holes).
   - Metatables (`__index` / `__newindex`) on both `$IMap` and `$SMap` tables,
     including inline-cached constant-key reads/writes (`t.foo`) on `$SMap`.
   - Runtime promotion past 32 string keys (`$shape_share_max`).
2. Existing stress tests `hash_churn.lua`, `hash_key_spread.lua`, `heavy.lua`,
   and full `ctest` (622+ tests across default, `-O0`, `--loop-chunk=1`,
   `--check-proofs`, `--spec-fail`, `test_freestanding`).
3. Wall-clock A/B on `RUNS=3 scripts/bench.sh`.
