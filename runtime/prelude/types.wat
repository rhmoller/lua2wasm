;; The value representation: every WasmGC type the runtime and the compiled
;; program share (strings, numbers, closures, tables and their shapes, the
;; inline caches, and the runtime's scratch structures).

  ;; --- value-rep types ---
  (type $LuaArr    (array (mut i8)))
  ;; $hash caches the FNV-1a hash of $bytes (0 = not yet computed; a computed
  ;; hash of 0 is stored as 1). Strings are immutable once visible to Lua, so the
  ;; cache never goes stale. Table lookups compare cached hashes before bytes,
  ;; and compile-time constants carry their hash from codegen.
  ;; $bytes is null only in a lazy string not yet read: read it through
  ;; $str_bytes (and the length through $str_length), never directly.
  (type $LuaString (sub (struct (field $bytes (mut (ref null $LuaArr))) (field $hash (mut i32)))))
  ;; A long `..` result ($lua_concat) before its bytes are read: $bytes
  ;; null, the length in $len. A $LuaRope is a node over the two operands; a
  ;; $LuaBufStr is the first $len bytes of a growable buffer that appends
  ;; write into. The first read flattens either ($lazy_flatten) and drops
  ;; the operands or the buffer.
  (type $LuaLazy   (sub $LuaString (struct (field $bytes (mut (ref null $LuaArr)))
                                           (field $hash (mut i32))
                                           (field $len i32))))
  (type $LuaRope   (sub final $LuaLazy (struct (field $bytes (mut (ref null $LuaArr)))
                                               (field $hash (mut i32))
                                               (field $len i32)
                                               (field $left (mut (ref null $LuaString)))
                                               (field $right (mut (ref null $LuaString))))))
  ;; $arr[0..$used) is written once and never changes (a grown $arr starts
  ;; with a copy of it), so every version of the buffer reads its prefix.
  (type $StrBuf    (struct (field $arr (mut (ref $LuaArr))) (field $used (mut i32))))
  (type $LuaBufStr (sub final $LuaLazy (struct (field $bytes (mut (ref null $LuaArr)))
                                               (field $hash (mut i32))
                                               (field $len i32)
                                               (field $buf (mut (ref null $StrBuf))))))
  ;; The short-string cache ($str_of_bytes): one string per slot.
  (type $StrCache  (array (mut (ref null $LuaString))))
  (type $LuaFloat  (sub (struct (field $v f64))))
  (type $LuaInt    (sub (struct (field $v i64))))
  (type $LuaBool   (sub (struct (field $b i32))))
  ;; --- closure / function types (mutually recursive) ---
  (type $Box       (sub (struct (field $v (mut anyref)))))
  ;; A captured local that only ever holds an integer (src/codegen/analysis.c,
  ;; "int boxes"): the value is the raw $i — no $LuaInt for one from 2^30 up —
  ;; and $v stays nil. A $Box still, so it sits in a closure's $UpvalArr.
  (type $IBox      (sub final $Box (struct (field $v (mut anyref)) (field $i (mut i64)))))
  (type $ArgArr    (array (mut anyref)))
  (type $UpvalArr  (array (mut (ref $Box))))
  ;; Per-activation to-be-closed stack: $items holds the values bound to
  ;; <close> variables in declaration order; $len is the live count.
  (type $Tbc       (struct (field $items (mut (ref $ArgArr))) (field $len (mut i32))))
  ;; Capture buffer for Lua patterns. Two i32 cells per capture:
  ;;   [2*i]   = subject byte offset where capture i starts
  ;;   [2*i+1] = length sentinel:
  ;;               >= 0  closed substring capture, that many bytes
  ;;               -1    open substring capture (still on the parser stack)
  ;;               -2    position capture (cell [2*i] is the 0-based pos)
  (type $CapArr    (array (mut i32)))
  ;; Call-frame line stack. Indexed by $call_depth: entry [d] is the
  ;; source line where the function currently at depth d+1 was called
  ;; from. error(msg, level) reads [depth - level] to build the
  ;; "<src>:<line>: " prefix; debug.traceback walks the whole stack.
  (type $LineArr   (array (mut i32)))
  ;; Growable byte buffer used by string.gsub. Owns a backing $LuaArr
  ;; that doubles on overflow.
  (type $Builder   (struct (field $arr (mut (ref $LuaArr)))
                           (field $len (mut i32))))
  (rec
    (type $LuaClosure (sub (struct (field $code (ref $LuaFn))
                                   (field $upvals (ref $UpvalArr))
                                   ;; estimated wasm frame bytes of $code, for
                                   ;; the stack-budget guard in $push_call_frame
                                   (field $weight i32)
                                   ;; single-result entry: see $LuaFn1
                                   (field $fast (ref $LuaFn1))
                                   ;; the user function's index ($user_N), -1 for a
                                   ;; builtin: what --check-proofs compares a call
                                   ;; the compiler made direct against
                                   (field $fid i32))))
    (type $LuaFn (func (param (ref $LuaClosure))
                       (param (ref $ArgArr))
                       (result (ref $ArgArr))))
    ;; The fast entry for a call that wants one result and passes at most
    ;; four arguments: arguments in a0..a3 (unused ones nil) plus their
    ;; count, the first result returned directly — no $ArgArr either side.
    ;; A user function with <= 4 parameters gets its own body for it
    ;; ($user_N_f); everything else (builtins, wider functions) gets
    ;; $fast_adapter, which packs the arguments for $code.
    (type $LuaFn1 (func (param (ref $LuaClosure))
                        (param anyref anyref anyref anyref) (param i32)
                        (result anyref))))
  ;; --- table type ---
  ;; The hash part keeps its keys in insertion order (so iteration stays
  ;; simple and `next` is well-defined) in a $Shape, and the values at the
  ;; same positions in the table's $vals. Lookups go through the shape's
  ;; open-addressing hash index $idx, which stores (key_position + 1) for each
  ;; populated slot; 0 means empty, -1 a tombstone. The index is power-of-two
  ;; sized and probed linearly (the load factor cap keeps chains short).
  ;; Tables built by adding the same string keys in the same order share one
  ;; immutable shape, reached through cached transitions; a table that turns
  ;; into a dictionary gets a private shape it mutates in place
  ;; (docs/design/23-table-shapes.md).
  (type $TArr (array (mut anyref)))
  (type $IArr (array (mut i32)))
  (type $FArr (array (mut f64)))
  (type $I64Arr (array (mut i64)))
  ;; $OMap's keys: tables, compared by ref.eq
  (type $EqArr (array (mut eqref)))
  (type $FMark (struct))
  (rec
    (type $Shape (sub (struct
      (field $keys (mut (ref $TArr)))   ;; keys[0..n) in insertion order
      (field $idx  (mut (ref $IArr)))
      (field $mask (mut i32))
      (field $n    (mut i32))
      (field $used (mut i32))           ;; occupied index slots: keys + tombstones
      ;; transition cache (shared shapes): key -> child shape, direct-mapped
      ;; by the key's hash, matched by key identity
      (field $tkeys (mut (ref null $TArr)))
      (field $tkids (mut (ref null $ShapeArr))))))
    (type $ShapeArr (array (mut (ref null $Shape)))))
  ;; Flat open-addressed specialized hash maps (docs/design/30-stage5-typed-maps.md).
  ;; Stored directly in $LuaTable.$shape (subtypes of $Shape with $n = 0, $mask = 0,
  ;; $idx = [0], and $LuaTable.$own = 2 for $IMap / 3 for $SMap / 4 for $OMap) so $LuaTable
  ;; stays 11 fields with zero overhead on non-dictionary tables.
  ;; $state byte per slot: 0 = EMPTY, 1 = TOMBSTONE ($mkeys[slot] kept intact for
  ;; next() mid-delete), 0x80|(h>>25) = LIVE with 7-bit hash fingerprint.
  ;; $vkind: 0=VK_ANY ($avals), 1=VK_I64 ($ivals), 2=VK_FLOAT ($fvals),
  ;;         3=VK_TRUE (all-true set, $SMap only), 4=VK_EMPTY (unallocated),
  ;;         5=VK_I32 ($i32vals, 4-byte signed ints; promotes one-way to VK_I64).
  ;; $IMap.$k64: 0 = 32-bit keys in $k32 ($IArr), 1 = 64-bit keys in $mkeys ($I64Arr).
  (type $IMap (sub final $Shape (struct
    (field $keys (mut (ref $TArr)))
    (field $idx  (mut (ref $IArr)))
    (field $mask (mut i32))
    (field $n    (mut i32))
    (field $used (mut i32))
    (field $tkeys (mut (ref null $TArr)))
    (field $tkids (mut (ref null $ShapeArr)))
    (field $state (mut (ref $LuaArr)))
    (field $k32   (mut (ref null $IArr)))
    (field $mkeys (mut (ref null $I64Arr)))
    (field $i32vals (mut (ref null $IArr)))
    (field $ivals (mut (ref null $I64Arr)))
    (field $fvals (mut (ref null $FArr)))
    (field $avals (mut (ref null $TArr)))
    (field $mmask (mut i32))
    (field $live  (mut i32))
    (field $vkind (mut i32))
    (field $k64   (mut i32)))))
  (type $SMap (sub final $Shape (struct
    (field $keys (mut (ref $TArr)))
    (field $idx  (mut (ref $IArr)))
    (field $mask (mut i32))
    (field $n    (mut i32))
    (field $used (mut i32))
    (field $tkeys (mut (ref null $TArr)))
    (field $tkids (mut (ref null $ShapeArr)))
    ;; Dense compact string-keyed map: primitive $sidx index table
    ;; (0=empty, bit31=1 live, >0 tombstone; bits 25..30 = 6-bit hash tag;
    ;; bits 0..24 = pos+1) + dense $mkeys and typed value arrays.
    (field $sidx (mut (ref $IArr)))
    (field $mkeys (mut (ref $StrCache)))
    (field $dead (mut (ref null $LuaArr)))
    (field $i32vals (mut (ref null $IArr)))
    (field $ivals (mut (ref null $I64Arr)))
    (field $fvals (mut (ref null $FArr)))
    (field $avals (mut (ref null $TArr)))
    (field $sn    (mut i32))
    (field $mmask (mut i32))
    (field $live  (mut i32))
    (field $sused (mut i32))
    (field $vkind (mut i32)))))
  (type $OMap (sub final $Shape (struct
    (field $keys (mut (ref $TArr)))
    (field $idx  (mut (ref $IArr)))
    (field $mask (mut i32))
    (field $n    (mut i32))
    (field $used (mut i32))
    (field $tkeys (mut (ref null $TArr)))
    (field $tkids (mut (ref null $ShapeArr)))
    ;; Dense compact table-keyed map ($own = 4): keyed by $LuaTable identity
    ;; ($LuaTable.$id hash + ref.eq), primitive $sidx index table, typed values.
    (field $sidx (mut (ref $IArr)))
    (field $mkeys (mut (ref $EqArr)))
    (field $dead (mut (ref null $LuaArr)))
    (field $i32vals (mut (ref null $IArr)))
    (field $ivals (mut (ref null $I64Arr)))
    (field $fvals (mut (ref null $FArr)))
    (field $avals (mut (ref null $TArr)))
    (field $sn    (mut i32))
    (field $mmask (mut i32))
    (field $live  (mut i32))
    (field $sused (mut i32))
    (field $vkind (mut i32)))))
  (rec
    (type $LuaTable (sub (struct
      (field $shape (mut (ref $Shape)))     ;; the hash part's key layout (or $IMap/$SMap/$OMap)
      (field $vals (mut (ref null $TArr)))  ;; hash values by key position
      ;; Hash-part mode: 0 = shared $Shape, 1 = private $Shape, 2 = $IMap, 3 = $SMap,
      ;; 4 = $OMap (table keys only; any other key demotes it to a private $Shape)
      (field $own  (mut i32))
      (field $meta (mut (ref null $LuaTable)))
      (field $id   i32)         ;; unique identity for hashing table keys
      ;; Array part: integer keys 1..$alen.
      ;; $akind == 0 (AK_MIXED): $arr[0..alen-1] (holes allowed, floats marked
      ;;   with $g_fmark and stored in $farr); last slot never nil.
      ;; $akind == 1 (AK_FLOAT): dense unboxed f64s in $farr[0..alen-1], no holes.
      ;; $akind == 2 (AK_INT):   dense unboxed i64s in $iarr[0..alen-1], no holes.
      ;; When $akind == 1, $iarr holding $g_ftag_mark says an integer may be
      ;; tagged in $farr (design note 31); sticky until $tab_ftag_clear finds
      ;; none. (A field of its own made every table bigger: hashtab lost 10%.)
      (field $arr  (mut (ref null $TArr)))
      (field $alen (mut i32))
      ;; parallel f64 storage for slots marked $g_fmark, or dense store when $akind == 1
      (field $fvals (mut (ref null $FArr)))
      (field $farr  (mut (ref null $FArr)))
      (field $akind (mut i32))
      (field $iarr  (mut (ref null $I64Arr)))))))

  ;; Table layouts (docs/design/26-table-layouts.md). A table built by a
  ;; constructor the whole-program analysis lays out (src/codegen/layout.c) is
  ;; a $LuaLayout: a $LuaTable whose extra struct fields hold its constant
  ;; keys' values, typed (codegen emits one final subtype per layout). Its
  ;; shape lists those keys like any table's; their value slots hold an $LMark
  ;; naming the struct field, so generic code reaches them through the
  ;; layout's getter and setter ($hval / $hset). Compiled code that knows the
  ;; layout reads the struct field directly.
  (type $LMark (struct (field $slot i32)))
  (rec
    (type $LuaLayout (sub $LuaTable (struct
      (field $shape (mut (ref $Shape)))
      (field $vals (mut (ref null $TArr)))
      (field $own  (mut i32))
      (field $meta (mut (ref null $LuaTable)))
      (field $id   i32)
      (field $arr  (mut (ref null $TArr)))
      (field $alen (mut i32))
      (field $fvals (mut (ref null $FArr)))
      (field $farr  (mut (ref null $FArr)))
      (field $akind (mut i32))
      (field $iarr  (mut (ref null $I64Arr)))
      (field $desc (ref $LDesc)))))
    (type $LDesc (struct (field $get (ref $LGetFn)) (field $set (ref $LSetFn))))
    (type $LGetFn (func (param (ref $LuaLayout)) (param i32) (result anyref)))
    (type $LSetFn (func (param (ref $LuaLayout)) (param i32) (param anyref))))

  ;; Slim sealed record tables (docs/design/29-stage4-sroa.md): layout tables
  ;; proven never to need a hash part, array part, or runtime metatable lookup.
  (type $LuaRecord (sub (struct)))

  ;; Inline caches for constant-key access sites (docs/design/23): codegen
  ;; gives every `t.name` read/write site an $IC and every `obj:m(...)` site a
  ;; $MIC, held in an immutable module global. $pos is valid for $shape: a
  ;; shape's key positions never change (a compaction installs a new $Shape),
  ;; so "table.shape == cached shape" proves the key sits at $pos.
  ;; A constant-key read's chain cache (index.wat, $xic_get): for a receiver
  ;; shape lacking the key, the __index chain that resolves it. Level i
  ;; holds the metatable's shape, "__index"'s position in it, the table it
  ;; holds and that table's shape; every shape was shared when cached (so
  ;; its keys don't change). The key sits at $cp in the last level's table,
  ;; or ($cp -1) nowhere, that table having no metatable: the read is nil.
  (type $XLv (struct (field $ms (ref $Shape)) (field $mp i32) (field $c (ref $LuaTable)) (field $cs (ref $Shape))))
  (type $XLvArr (array (mut (ref $XLv))))
  (type $XIC (struct
    (field $s1 (ref $Shape))
    (field $lv (ref $XLvArr))
    (field $cp i32)
    (field $next (mut (ref null $XIC)))))
  (type $IC (struct (field $shape (mut (ref null $Shape))) (field $pos (mut i32))
                    (field $x (mut (ref null $XIC)))))   ;; chain cache entries (up to $xic_max)
  ;; A site's entries are a chain of up to $mic_max (a polymorphic site:
  ;; instances of several classes sharing a shape, each with its metatable).
  (type $MIC (struct
    (field $s1 (mut (ref null $Shape)))      ;; a receiver shape lacking the key (shared)
    (field $ms (mut (ref null $Shape)))      ;; the metatable's shape ...
    (field $mp (mut i32))                    ;; ... and "__index"'s position in it
    (field $c  (mut (ref null $LuaTable)))   ;; the __index table (null: entry unused)
    (field $cs (mut (ref null $Shape)))      ;; its shape ...
    (field $cp (mut i32))                    ;; ... and the method's position in it
    (field $next (mut (ref null $MIC)))))    ;; the site's next entry
