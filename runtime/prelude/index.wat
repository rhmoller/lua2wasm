;; Lua indexing: t[k] reads and writes through __index / __newindex, the
;; inline-cached constant-key and method sites, and the typed entry points
;; specialized code calls.

  ;; Lookup that walks the __index metamethod chain (with cycle limit).
  (func $tab_get (param $t (ref $LuaTable)) (param $k anyref) (result anyref)
    (local $v anyref)
    (local.set $v (call $tab_get_raw (local.get $t) (local.get $k)))
    (if (i32.eqz (ref.is_null (local.get $v))) (then (return (local.get $v))))
    (call $tab_get_miss (local.get $t) (local.get $k) (i32.const 64)))

  ;; The __index chain after a raw miss on $t: a table __index continues the
  ;; lookup there (recursing with a depth cap against cycles), a function
  ;; __index is called, anything else yields nil.
  (func $tab_get_miss (param $t (ref $LuaTable)) (param $k anyref) (param $depth i32) (result anyref)
    (local $v anyref) (local $mt (ref null $LuaTable)) (local $idx anyref)
    (local $nt (ref $LuaTable))
    (local.set $mt (struct.get $LuaTable $meta (local.get $t)))
    (if (ref.is_null (local.get $mt)) (then (return (ref.null any))))
    (local.set $idx (call $tab_get_str (ref.as_non_null (local.get $mt))
                                        (ref.as_non_null (global.get $g_mkey_index))))
    (if (ref.is_null (local.get $idx)) (then (return (ref.null any))))
    (if (ref.test (ref $LuaTable) (local.get $idx))
      (then
        (if (i32.le_s (local.get $depth) (i32.const 1)) (then (return (ref.null any))))
        (local.set $nt (ref.cast (ref $LuaTable) (local.get $idx)))
        (local.set $v (call $tab_get_raw (local.get $nt) (local.get $k)))
        (if (i32.eqz (ref.is_null (local.get $v))) (then (return (local.get $v))))
        (return (call $tab_get_miss (local.get $nt) (local.get $k)
                                    (i32.sub (local.get $depth) (i32.const 1))))))
    (if (ref.test (ref $LuaClosure) (local.get $idx))
      (then (return
        (call $call_mm1 (local.get $idx) (local.get $t) (local.get $k) (ref.null any) (i32.const 2)))))
    (ref.null any))

  ;; `t.name` / `t["lit"]` read with a compile-time constant string key — the
  ;; codegen entry point for field access. The key is a hoisted module global,
  ;; so it is the very object stored by a constructor or assignment using the
  ;; same literal, and the lookup usually resolves on identity. Strings never
  ;; hit the array part, so this goes straight to the hash part, then the
  ;; __index chain; a non-table receiver defers to $lua_index (string lib /
  ;; error).
  (func $lua_index_sk (param $tv anyref) (param $k (ref $LuaString)) (param $line i32) (result anyref)
    (local $t (ref $LuaTable)) (local $v anyref) (local $full i32)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        ;; Callers pass hoisted constants (codegen kstr globals), whose hash is
        ;; precomputed and never 0, so read the field instead of calling
        ;; $str_hash.
        (local.set $full (struct.get $LuaString $hash (local.get $k)))
        (local.set $v (call $tab_get_str_h (local.get $t) (local.get $k) (local.get $full)))
        (if (i32.eqz (ref.is_null (local.get $v))) (then (return (local.get $v))))
        (return (call $tab_get_miss_str (local.get $t) (local.get $k) (local.get $full) (i32.const 64)))))
    (call $lua_index (local.get $tv) (local.get $k) (local.get $line)))

  ;; --- inline-cached constant-key access ---
  ;; `t.name` read: when the table's shape is the site's cached shape the
  ;; value is at the cached position; anything else (another shape, a nil
  ;; value, a non-table) takes $lua_index_ic_miss, which refills the cache.
  (func $lua_index_ic (param $tv anyref) (param $k (ref $LuaString)) (param $line i32) (param $ic (ref $IC))
                      (result anyref)
    (local $t (ref $LuaTable)) (local $v anyref) (local $pos i32)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (ref.eq (struct.get $LuaTable $shape (local.get $t)) (struct.get $IC $shape (local.get $ic)))
          (then
            (local.set $pos (struct.get $IC $pos (local.get $ic)))
            (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $vals (local.get $t)))
                                           (local.get $pos)))
            (if (ref.test (ref $LMark) (local.get $v))
              (then (return (call $layout_get (local.get $t) (local.get $v)))))
            (if (ref.test (ref $FMark) (local.get $v))
              (then (return (call $make_float (array.get $FArr
                (ref.as_non_null (struct.get $LuaTable $fvals (local.get $t))) (local.get $pos))))))
            (if (i32.eqz (ref.is_null (local.get $v))) (then (return (local.get $v))))))))
    (return_call $lua_index_ic_miss (local.get $tv) (local.get $k) (local.get $line) (local.get $ic)))
  ;; Cache the key's position for the table's shape (a key present with a nil
  ;; value is cached too: the hit path treats nil as a miss), then do the
  ;; ordinary lookup.
  (func $ic_fill (param $tv anyref) (param $k (ref $LuaString)) (param $ic (ref $IC))
    (local $t (ref $LuaTable)) (local $i i32)
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))) (then (return)))
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (local.set $i (call $tab_find_str (local.get $t) (local.get $k) (struct.get $LuaString $hash (local.get $k))))
    (if (i32.lt_s (local.get $i) (i32.const 0))
      (then (call $xic_fill (local.get $t) (local.get $k) (local.get $ic)) (return)))  ;; absent: the chain
    (struct.set $IC $shape (local.get $ic) (struct.get $LuaTable $shape (local.get $t)))
    (struct.set $IC $pos (local.get $ic) (local.get $i)))
  (func $lua_index_ic_miss (param $tv anyref) (param $k (ref $LuaString)) (param $line i32) (param $ic (ref $IC))
                           (result anyref)
    (local $hit i32) (local $v anyref)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (call $xic_get (ref.cast (ref $LuaTable) (local.get $tv)) (local.get $ic))
        (local.set $v)
        (if (then (return (local.get $v))))))
    (call $ic_fill (local.get $tv) (local.get $k) (local.get $ic))
    (call $lua_index_sk (local.get $tv) (local.get $k) (local.get $line)))

  ;; A read whose key the receiver lacks, resolved through its __index chain
  ;; of tables: the chain cache ($XIC, types.wat). (1, value) on a hit.
  (func $xic_get (param $t (ref $LuaTable)) (param $ic (ref $IC)) (result i32 anyref)
    (local $e (ref null $XIC)) (local $cur (ref $LuaTable)) (local $m (ref null $LuaTable))
    (local $lv (ref $XLvArr)) (local $L (ref $XLv)) (local $i i32) (local $cp i32) (local $v anyref)
    (local.set $e (struct.get $IC $x (local.get $ic)))
    (block $done
      (loop $entry
        (br_if $done (ref.is_null (local.get $e)))
        (block $no
          (br_if $no (i32.eqz (ref.eq (struct.get $LuaTable $shape (local.get $t))
                                      (struct.get $XIC $s1 (ref.as_non_null (local.get $e))))))
          (local.set $cur (local.get $t))
          (local.set $lv (struct.get $XIC $lv (ref.as_non_null (local.get $e))))
          (local.set $i (i32.const 0))
          (block $levels_done
            (loop $level
              (br_if $levels_done (i32.ge_u (local.get $i) (array.len (local.get $lv))))
              (local.set $L (array.get $XLvArr (local.get $lv) (local.get $i)))
              (local.set $m (struct.get $LuaTable $meta (local.get $cur)))
              (br_if $no (ref.is_null (local.get $m)))
              (br_if $no (i32.eqz (ref.eq (struct.get $LuaTable $shape (ref.as_non_null (local.get $m)))
                                          (struct.get $XLv $ms (local.get $L)))))
              (br_if $no (i32.eqz (ref.eq
                (ref.cast (ref null eq) (call $hval (ref.as_non_null (local.get $m)) (struct.get $XLv $mp (local.get $L))))
                (struct.get $XLv $c (local.get $L)))))
              (local.set $cur (struct.get $XLv $c (local.get $L)))
              (br_if $no (i32.eqz (ref.eq (struct.get $LuaTable $shape (local.get $cur)) (struct.get $XLv $cs (local.get $L)))))
              (local.set $i (i32.add (local.get $i) (i32.const 1)))
              (br $level)))
          (local.set $cp (struct.get $XIC $cp (ref.as_non_null (local.get $e))))
          (if (i32.lt_s (local.get $cp) (i32.const 0))
            (then
              (br_if $no (i32.eqz (ref.is_null (struct.get $LuaTable $meta (local.get $cur)))))
              (return (i32.const 1) (ref.null any))))
          (local.set $v (call $hval (local.get $cur) (local.get $cp)))
          (br_if $no (ref.is_null (local.get $v)))
          (if (ref.test (ref $FMark) (local.get $v))
            (then (local.set $v (call $make_float (array.get $FArr
              (ref.as_non_null (struct.get $LuaTable $fvals (local.get $cur))) (local.get $cp))))))
          (return (i32.const 1) (local.get $v)))
        (local.set $e (struct.get $XIC $next (ref.as_non_null (local.get $e))))
        (br $entry)))
    (i32.const 0) (ref.null any))

  ;; Cache how a read of a key the receiver lacks resolves, when the chain is
  ;; tables with shared shapes, at most $xic_depth deep, ending where the key
  ;; is present (non-nil) or in a table without a metatable. A site keeps
  ;; up to $xic_max entries; past that a fill replaces the first.
  (global $xic_depth i32 (i32.const 4))
  (global $xic_max i32 (i32.const 4))
  (func $xic_fill (param $t (ref $LuaTable)) (param $k (ref $LuaString)) (param $ic (ref $IC))
    (local $full i32) (local $cur (ref $LuaTable)) (local $m (ref null $LuaTable)) (local $mp i32)
    (local $iv anyref) (local $c (ref $LuaTable)) (local $p i32) (local $n i32) (local $cp i32)
    (local $lv (ref $XLvArr)) (local $tmp (ref $XLvArr)) (local $e (ref null $XIC)) (local $cnt i32)
    (local.set $full (struct.get $LuaString $hash (local.get $k)))
    (if (struct.get $LuaTable $own (local.get $t)) (then (return)))
    (if (i32.ge_s (call $tab_find_str (local.get $t) (local.get $k) (local.get $full)) (i32.const 0)) (then (return)))
    (local.set $cur (local.get $t))
    (local.set $lv (array.new_fixed $XLvArr 0))
    (local.set $cp (i32.const -1))
    (block $end
      (loop $level
        (local.set $m (struct.get $LuaTable $meta (local.get $cur)))
        (br_if $end (ref.is_null (local.get $m)))                  ;; absent everywhere: nil
        (if (struct.get $LuaTable $own (ref.as_non_null (local.get $m))) (then (return)))
        (local.set $mp (call $tab_find_str (ref.as_non_null (local.get $m)) (ref.as_non_null (global.get $g_mkey_index))
                                           (struct.get $LuaString $hash (ref.as_non_null (global.get $g_mkey_index)))))
        (if (i32.lt_s (local.get $mp) (i32.const 0)) (then (return)))  ;; no __index: not cached
        (local.set $iv (call $hval (ref.as_non_null (local.get $m)) (local.get $mp)))
        (if (i32.eqz (ref.test (ref $LuaTable) (local.get $iv))) (then (return)))  ;; a function: not cached
        (local.set $c (ref.cast (ref $LuaTable) (local.get $iv)))
        (if (struct.get $LuaTable $own (local.get $c)) (then (return)))
        (if (i32.ge_s (local.get $n) (global.get $xic_depth)) (then (return)))
        (local.set $tmp (array.new $XLvArr
          (struct.new $XLv (struct.get $LuaTable $shape (ref.as_non_null (local.get $m))) (local.get $mp)
                           (local.get $c) (struct.get $LuaTable $shape (local.get $c)))
          (i32.add (local.get $n) (i32.const 1))))
        (array.copy $XLvArr $XLvArr (local.get $tmp) (i32.const 0) (local.get $lv) (i32.const 0) (local.get $n))
        (local.set $lv (local.get $tmp))
        (local.set $n (i32.add (local.get $n) (i32.const 1)))
        (local.set $p (call $tab_find_str (local.get $c) (local.get $k) (local.get $full)))
        (if (i32.ge_s (local.get $p) (i32.const 0))
          (then
            (if (ref.is_null (call $hval (local.get $c) (local.get $p))) (then (return)))  ;; present but nil
            (local.set $cp (local.get $p))
            (br $end)))
        (local.set $cur (local.get $c))
        (br $level)))
    ;; the site's entries: append while fewer than $xic_max, else replace the first
    (local.set $e (struct.get $IC $x (local.get $ic)))
    (if (ref.is_null (local.get $e))
      (then (struct.set $IC $x (local.get $ic)
              (struct.new $XIC (struct.get $LuaTable $shape (local.get $t)) (local.get $lv) (local.get $cp) (ref.null $XIC)))
            (return)))
    (local.set $cnt (i32.const 1))
    (loop $walk
      (if (i32.eqz (ref.is_null (struct.get $XIC $next (ref.as_non_null (local.get $e)))))
        (then
          (local.set $e (struct.get $XIC $next (ref.as_non_null (local.get $e))))
          (local.set $cnt (i32.add (local.get $cnt) (i32.const 1)))
          (br $walk))))
    (if (i32.lt_s (local.get $cnt) (global.get $xic_max))
      (then (struct.set $XIC $next (ref.as_non_null (local.get $e))
              (struct.new $XIC (struct.get $LuaTable $shape (local.get $t)) (local.get $lv) (local.get $cp) (ref.null $XIC))))
      (else (struct.set $IC $x (local.get $ic)
              (struct.new $XIC (struct.get $LuaTable $shape (local.get $t)) (local.get $lv) (local.get $cp)
                (struct.get $XIC $next (ref.as_non_null (struct.get $IC $x (local.get $ic)))))))))

  ;; The maybe-typed cell form of $lua_index_ic (see $lua_index_sk_cell).
  (func $lua_index_ic_cell (param $tv anyref) (param $k (ref $LuaString)) (param $line i32) (param $ic (ref $IC))
                           (result i32 i64 f64 anyref)
    (local $t (ref $LuaTable)) (local $v anyref) (local $pos i32)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (ref.eq (struct.get $LuaTable $shape (local.get $t)) (struct.get $IC $shape (local.get $ic)))
          (then
            (local.set $pos (struct.get $IC $pos (local.get $ic)))
            (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $vals (local.get $t)))
                                           (local.get $pos)))
            (if (ref.test (ref $LMark) (local.get $v))
              (then (local.set $v (call $layout_get (local.get $t) (local.get $v)))))
            (if (ref.test (ref $FMark) (local.get $v))
              (then
                (i32.const 2) (i64.const 0)
                (array.get $FArr (ref.as_non_null (struct.get $LuaTable $fvals (local.get $t))) (local.get $pos))
                (ref.null any)
                (return)))
            (if (i32.eqz (ref.is_null (local.get $v)))
              (then (call $unbox_num (local.get $v)) (local.get $v) (return)))))
        (call $xic_get (local.get $t) (local.get $ic))
        (local.set $v)
        (if (then (call $unbox_num (local.get $v)) (local.get $v) (return)))))
    (call $ic_fill (local.get $tv) (local.get $k) (local.get $ic))
    (return_call $lua_index_sk_cell (local.get $tv) (local.get $k) (local.get $line)))

  ;; `t.name = v`: at the cached position a present key — or any key when
  ;; the table has no metatable — is a raw overwrite (nil deletes). An absent
  ;; key under a metatable (__newindex), another shape or a new key takes the
  ;; ordinary setter.
  (func $lua_tabset_ic (param $ic (ref $IC)) (param $tv anyref) (param $k (ref $LuaString)) (param $v anyref)
    (local $t (ref $LuaTable)) (local $pos i32) (local $vals (ref $TArr))
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (ref.eq (struct.get $LuaTable $shape (local.get $t)) (struct.get $IC $shape (local.get $ic)))
          (then
            (local.set $pos (struct.get $IC $pos (local.get $ic)))
            (local.set $vals (ref.as_non_null (struct.get $LuaTable $vals (local.get $t))))
            (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
              (then (call $hset (local.get $t) (local.get $pos) (local.get $v)) (return)))
            (if (i32.eqz (ref.is_null (array.get $TArr (local.get $vals) (local.get $pos))))
              (then (call $hset (local.get $t) (local.get $pos) (local.get $v)) (return)))))))
    (call $ic_fill (local.get $tv) (local.get $k) (local.get $ic))
    (call $lua_tabset_sk (local.get $tv) (local.get $k) (local.get $v)))
  (func $lua_tabset_ic_f (param $ic (ref $IC)) (param $tv anyref) (param $k (ref $LuaString)) (param $f f64)
    (local $t (ref $LuaTable)) (local $pos i32) (local $vals (ref $TArr))
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (ref.eq (struct.get $LuaTable $shape (local.get $t)) (struct.get $IC $shape (local.get $ic)))
          (then
            (local.set $pos (struct.get $IC $pos (local.get $ic)))
            (local.set $vals (ref.as_non_null (struct.get $LuaTable $vals (local.get $t))))
            (if (i32.or (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
                        (i32.eqz (ref.is_null (array.get $TArr (local.get $vals) (local.get $pos)))))
              (then
                (call $hset_f (local.get $t) (local.get $pos) (local.get $f))
                (return)))))))
    (call $ic_fill (local.get $tv) (local.get $k) (local.get $ic))
    (call $lua_tabset_sk_f (local.get $tv) (local.get $k) (local.get $f)))

;; `obj:m` method lookup. The cached case is the usual class pattern: the
  ;; receiver's (shared) shape lacks the key, its metatable has __index at a
  ;; cached position, that slot still holds the cached class table, and the
  ;; class's shape has the method at a cached position. Five identity checks
  ;; instead of three hash probes; anything else takes $lua_method_ic_miss.
  ;; A string receiver (`s:byte(i)`) is the same with the string metatable
  ;; and the string library as the class; its entry has no receiver shape
  ;; ($s1 null), so a table receiver never matches it.
  (func $lua_method_ic (param $tv anyref) (param $k (ref $LuaString)) (param $line i32) (param $ic (ref $MIC))
                       (result anyref)
    (local $t (ref null $LuaTable)) (local $m (ref null $LuaTable)) (local $c (ref $LuaTable)) (local $v anyref)
    (local $e (ref null $MIC))
    (block $miss
      (if (ref.test (ref $LuaString) (local.get $tv))
        (then (local.set $m (global.get $g_string_mt)))
        (else
          (br_if $miss (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))))
          (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
          (local.set $m (struct.get $LuaTable $meta (ref.as_non_null (local.get $t))))))
      (br_if $miss (ref.is_null (local.get $m)))
      ;; each entry of the site's chain: the receiver's shape, its
      ;; metatable's shape, the class its __index holds, the class's shape
      (local.set $e (local.get $ic))
      (loop $next
        (block $no
          (br_if $no (ref.is_null (struct.get $MIC $c (ref.as_non_null (local.get $e)))))
          (if (i32.eqz (ref.is_null (local.get $t)))
            (then (br_if $no (i32.eqz (ref.eq (struct.get $LuaTable $shape (ref.as_non_null (local.get $t)))
                                              (struct.get $MIC $s1 (ref.as_non_null (local.get $e))))))))
          (br_if $no (i32.eqz (ref.eq (struct.get $LuaTable $shape (ref.as_non_null (local.get $m)))
                                      (struct.get $MIC $ms (ref.as_non_null (local.get $e))))))
          (br_if $no (i32.eqz (ref.eq
            (ref.cast (ref null eq) (call $hval (ref.as_non_null (local.get $m)) (struct.get $MIC $mp (ref.as_non_null (local.get $e)))))
            (struct.get $MIC $c (ref.as_non_null (local.get $e))))))
          (local.set $c (ref.as_non_null (struct.get $MIC $c (ref.as_non_null (local.get $e)))))
          (br_if $no (i32.eqz (ref.eq (struct.get $LuaTable $shape (local.get $c)) (struct.get $MIC $cs (ref.as_non_null (local.get $e))))))
          (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $vals (local.get $c)))
                                         (struct.get $MIC $cp (ref.as_non_null (local.get $e)))))
          (if (ref.test (ref $LMark) (local.get $v))
            (then (local.set $v (call $layout_get (local.get $c) (local.get $v)))))
          (br_if $no (ref.is_null (local.get $v)))
          (br_if $no (ref.test (ref $FMark) (local.get $v)))
          (return (local.get $v)))
        (local.set $e (struct.get $MIC $next (ref.as_non_null (local.get $e))))
        (br_if $next (i32.eqz (ref.is_null (local.get $e))))))
    (return_call $lua_method_ic_miss (local.get $tv) (local.get $k) (local.get $line) (local.get $ic)))
  ;; A site's chain grows to this many entries; past it a miss refills the
  ;; first.
  (global $mic_max i32 (i32.const 4))
  ;; The entry a miss fills: the first unused one; else a new one at the end
  ;; of a chain shorter than $mic_max; else the first.
  (func $mic_slot (param $ic (ref $MIC)) (result (ref $MIC))
    (local $e (ref $MIC)) (local $n i32) (local $nx (ref null $MIC))
    (local.set $e (local.get $ic))
    (loop $walk
      (if (ref.is_null (struct.get $MIC $c (local.get $e))) (then (return (local.get $e))))
      (local.set $n (i32.add (local.get $n) (i32.const 1)))
      (local.set $nx (struct.get $MIC $next (local.get $e)))
      (if (i32.eqz (ref.is_null (local.get $nx)))
        (then (local.set $e (ref.as_non_null (local.get $nx))) (br $walk))))
    (if (i32.ge_s (local.get $n) (global.get $mic_max)) (then (return (local.get $ic))))
    (local.set $nx (struct.new $MIC (ref.null $Shape) (ref.null $Shape) (i32.const 0)
                                    (ref.null $LuaTable) (ref.null $Shape) (i32.const 0) (ref.null $MIC)))
    (struct.set $MIC $next (local.get $e) (local.get $nx))
    (ref.as_non_null (local.get $nx)))
  (func $lua_method_ic_miss (param $tv anyref) (param $k (ref $LuaString)) (param $line i32) (param $ic (ref $MIC))
                            (result anyref)
    (local $t (ref $LuaTable)) (local $m (ref null $LuaTable)) (local $c (ref $LuaTable)) (local $full i32)
    (local $mp i32) (local $cp i32) (local $iv anyref) (local $s1 (ref null $Shape)) (local $e (ref $MIC))
    (local.set $full (struct.get $LuaString $hash (local.get $k)))
    (block $nocache
      (if (ref.test (ref $LuaString) (local.get $tv))
        (then (local.set $m (call $get_string_mt)))
        (else
          (br_if $nocache (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))))
          (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
          ;; absence is a property of a shared shape only (an owned one can grow)
          (br_if $nocache (struct.get $LuaTable $own (local.get $t)))
          (br_if $nocache (i32.ge_s (call $tab_find_str (local.get $t) (local.get $k) (local.get $full)) (i32.const 0)))
          (local.set $m (struct.get $LuaTable $meta (local.get $t)))
          (local.set $s1 (struct.get $LuaTable $shape (local.get $t)))))
      (br_if $nocache (ref.is_null (local.get $m)))
      (local.set $mp (call $tab_find_str (ref.as_non_null (local.get $m)) (ref.as_non_null (global.get $g_mkey_index))
                                         (struct.get $LuaString $hash (ref.as_non_null (global.get $g_mkey_index)))))
      (br_if $nocache (i32.lt_s (local.get $mp) (i32.const 0)))
      (local.set $iv (call $hval (ref.as_non_null (local.get $m)) (local.get $mp)))
      (br_if $nocache (i32.eqz (ref.test (ref $LuaTable) (local.get $iv))))
      (local.set $c (ref.cast (ref $LuaTable) (local.get $iv)))
      (local.set $cp (call $tab_find_str (local.get $c) (local.get $k) (local.get $full)))
      (br_if $nocache (i32.lt_s (local.get $cp) (i32.const 0)))
      (br_if $nocache (ref.is_null (array.get $TArr (ref.as_non_null (struct.get $LuaTable $vals (local.get $c))) (local.get $cp))))
      (local.set $e (call $mic_slot (local.get $ic)))
      (struct.set $MIC $s1 (local.get $e) (local.get $s1))
      (struct.set $MIC $ms (local.get $e) (struct.get $LuaTable $shape (ref.as_non_null (local.get $m))))
      (struct.set $MIC $mp (local.get $e) (local.get $mp))
      (struct.set $MIC $c  (local.get $e) (local.get $c))
      (struct.set $MIC $cs (local.get $e) (struct.get $LuaTable $shape (local.get $c)))
      (struct.set $MIC $cp (local.get $e) (local.get $cp)))
    (call $lua_index_sk (local.get $tv) (local.get $k) (local.get $line)))

  ;; $tab_get_miss for a string key with known hash: the method-dispatch path
  ;; (instance miss -> class via __index), every probe string-specialized.
  (func $tab_get_miss_str (param $t (ref $LuaTable)) (param $k (ref $LuaString)) (param $full i32)
                          (param $depth i32) (result anyref)
    (local $v anyref) (local $mt (ref null $LuaTable)) (local $idx anyref)
    (local $nt (ref $LuaTable)) (local $mk (ref $LuaString))
    (local.set $mt (struct.get $LuaTable $meta (local.get $t)))
    (if (ref.is_null (local.get $mt)) (then (return (ref.null any))))
    (local.set $mk (ref.as_non_null (global.get $g_mkey_index)))
    (local.set $idx (call $tab_get_str_h (ref.as_non_null (local.get $mt)) (local.get $mk)
                                         (struct.get $LuaString $hash (local.get $mk))))
    (if (ref.is_null (local.get $idx)) (then (return (ref.null any))))
    (if (ref.test (ref $LuaTable) (local.get $idx))
      (then
        (if (i32.le_s (local.get $depth) (i32.const 1)) (then (return (ref.null any))))
        (local.set $nt (ref.cast (ref $LuaTable) (local.get $idx)))
        (local.set $v (call $tab_get_str_h (local.get $nt) (local.get $k) (local.get $full)))
        (if (i32.eqz (ref.is_null (local.get $v))) (then (return (local.get $v))))
        (return (call $tab_get_miss_str (local.get $nt) (local.get $k) (local.get $full)
                                        (i32.sub (local.get $depth) (i32.const 1))))))
    (if (ref.test (ref $LuaClosure) (local.get $idx))
      (then (return
        (call $call_mm1 (local.get $idx) (local.get $t) (local.get $k) (ref.null any) (i32.const 2)))))
    (ref.null any))

  ;; `t.name = v` with a constant string key: no metatable means a plain hash
  ;; store (a string key needs none of $tab_set's nil/NaN/integer-key
  ;; normalization); otherwise the boxed setter handles __newindex.
  (func $lua_tabset_sk (param $tv anyref) (param $k (ref $LuaString)) (param $v anyref)
    (local $t (ref $LuaTable)) (local $full i32) (local $i i32) (local $mt (ref null $LuaTable))
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv)))
      (then (call $throw_lit (i32.const 200) (i32.const 24))))   ;; "attempt to index a value"
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (local.set $full (struct.get $LuaString $hash (local.get $k)))
    (local.set $mt (struct.get $LuaTable $meta (local.get $t)))
    (if (ref.is_null (local.get $mt))
      (then (call $tab_set_hash_str (local.get $t) (local.get $k) (local.get $full) (local.get $v))
            (return)))
    ;; Metatable present (an object): __newindex only fires for an ABSENT key,
    ;; so a present one is a plain overwrite — the common `self.x = …` case.
    (if (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 3))
      (then
        (local.set $i (call $smap_find_h (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t)))
                                         (local.get $k) (local.get $full)))
        (if (i32.ge_s (local.get $i) (i32.const 0))
          (then
            (if (ref.is_null (local.get $v))
              (then (call $smap_del_h (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t)))
                                      (local.get $k) (local.get $full)))
              (else (call $smap_set_slot (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t)))
                                         (local.get $i) (local.get $v))))
            (return))))
      (else (if (i32.lt_u (struct.get $LuaTable $own (local.get $t)) (i32.const 2))
        (then
          (local.set $i (call $tab_find_str (local.get $t) (local.get $k) (local.get $full)))
          (if (i32.ge_s (local.get $i) (i32.const 0))
            (then (if (i32.eqz (ref.is_null (array.get $TArr
                        (ref.as_non_null (struct.get $LuaTable $vals (local.get $t))) (local.get $i))))
              (then
                (call $hset (local.get $t) (local.get $i) (local.get $v))
                (return)))))))))
    ;; Absent: no __newindex means a raw insert; otherwise the generic setter
    ;; runs the function/table forms.
    (if (ref.is_null (call $tab_get_str (ref.as_non_null (local.get $mt))
                                        (ref.as_non_null (global.get $g_mkey_newindex))))
      (then (call $tab_set_hash_str (local.get $t) (local.get $k) (local.get $full) (local.get $v))
            (return)))
    (call $lua_tabset (local.get $tv) (local.get $k) (local.get $v)))

  ;; Lua-spec lookup `t[k]` on an arbitrary value. Tables go through
  ;; tab_get (which already walks __index); strings transparently
  ;; redirect to the `string` library (the implicit per-type metatable
  ;; in reference Lua). Anything else throws an error string carrying
  ;; the caller's source line so user code sees a real message instead
  ;; of a wasm ref.cast trap.
  (func $lua_index (param $v anyref) (param $k anyref) (param $line i32) (result anyref)
    (local $tab anyref)
    (if (ref.test (ref $LuaTable) (local.get $v))
      (then (return (call $tab_get
        (ref.cast (ref $LuaTable) (local.get $v)) (local.get $k)))))
    (if (ref.test (ref $LuaString) (local.get $v))
      (then
        ;; Resolve through the string metatable's __index (the string library
        ;; table, captured when the metatable was first built) rather than a
        ;; live _G.string read — so reassigning `string` doesn't break methods,
        ;; matching reference Lua, and any __index chain on that table is
        ;; honoured. ($get_string_mt caches, so this is also one fewer hash
        ;; lookup than re-fetching _G.string each time.)
        (local.set $tab (call $tab_get_raw (call $get_string_mt)
          (ref.as_non_null (global.get $g_mkey_index))))
        (if (ref.test (ref $LuaTable) (local.get $tab))
          (then (return (call $tab_get
            (ref.cast (ref $LuaTable) (local.get $tab)) (local.get $k)))))
        (return (ref.null any))))
    ;; Other types (nil, number, boolean, ...): "attempt to index a value",
    ;; matching the write path ($lua_tabset) and rawget, at the index
    ;; expression's own source line ($line) rather than the topmost frame's.
    (call $throw_lit_at (i32.const 200) (i32.const 24) (local.get $line))
    (unreachable))

  (func $get_metamethod (param $v anyref) (param $key (ref $LuaString)) (result anyref)
    (local $t (ref $LuaTable)) (local $mt (ref null $LuaTable))
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $v))) (then (return (ref.null any))))
    (local.set $t (ref.cast (ref $LuaTable) (local.get $v)))
    (local.set $mt (struct.get $LuaTable $meta (local.get $t)))
    (if (ref.is_null (local.get $mt)) (then (return (ref.null any))))
    (call $tab_get_str (ref.as_non_null (local.get $mt)) (local.get $key)))

  ;; `t[k] = v` with __newindex dispatch and an unboxed integer key — where
  ;; `t[<int-typed>] = v` goes when the codegen's inline array-part write misses
  ;; (src/codegen/arrays.c). No metatable -> raw set with the raw key (no
  ;; boxing); otherwise fall back to the boxed-key setter for __newindex.
  (func $lua_tabset_ik (param $tv anyref) (param $k i64) (param $v anyref)
    (local $t (ref $LuaTable))
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv)))
      (then (call $throw_lit (i32.const 200) (i32.const 24))))   ;; "attempt to index a value"
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
      (then (call $tab_set_ik (local.get $t) (local.get $k) (local.get $v)) (return)))
    (call $lua_tabset (local.get $tv) (call $make_int (local.get $k)) (local.get $v)))
;; The miss path of an inline `t[<int>] = v` (src/codegen/arrays.c): an
  ;; append at #array part + 1 that nothing else could see goes straight in;
  ;; anything else takes $lua_tabset_ik.
  (func $lua_tabset_ik_miss (param $tv anyref) (param $k i64) (param $v anyref)
    (local $t (ref $LuaTable)) (local $alen i32)
    (if (i32.and (ref.test (ref $LuaTable) (local.get $tv)) (i32.eqz (ref.is_null (local.get $v))))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (local.set $alen (struct.get $LuaTable $alen (local.get $t)))
        (if (i64.eq (local.get $k) (i64.add (i64.extend_i32_u (local.get $alen)) (i64.const 1)))
          (then (if (i32.eqz (call $arr_append_blocked (local.get $t)))
            (then
              (array.set $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $alen) (local.get $v))
              (struct.set $LuaTable $alen (local.get $t) (i32.add (local.get $alen) (i32.const 1)))
              (return)))))))
    (return_call $lua_tabset_ik (local.get $tv) (local.get $k) (local.get $v)))
  ;; `t.name = <f64>` (constant key). Mirrors $lua_tabset_sk's metatable rules.
  (func $lua_tabset_sk_f (param $tv anyref) (param $k (ref $LuaString)) (param $f f64)
    (local $t (ref $LuaTable)) (local $full i32) (local $i i32) (local $mt (ref null $LuaTable))
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv)))
      (then (call $throw_lit (i32.const 200) (i32.const 24))))   ;; "attempt to index a value"
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (local.set $full (struct.get $LuaString $hash (local.get $k)))
    (local.set $mt (struct.get $LuaTable $meta (local.get $t)))
    (if (ref.is_null (local.get $mt))
      (then (call $tab_set_f_hash_str (local.get $t) (local.get $k) (local.get $full) (local.get $f))
            (return)))
    (if (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 3))
      (then
        (local.set $i (call $smap_find_h (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t)))
                                         (local.get $k) (local.get $full)))
        (if (i32.ge_s (local.get $i) (i32.const 0))
          (then
            (call $smap_set_slot_f (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t)))
                                   (local.get $i) (local.get $f))
            (return))))
      (else (if (i32.lt_u (struct.get $LuaTable $own (local.get $t)) (i32.const 2))
        (then
          (local.set $i (call $tab_find_str (local.get $t) (local.get $k) (local.get $full)))
          (if (i32.ge_s (local.get $i) (i32.const 0))
            (then (if (i32.eqz (ref.is_null (array.get $TArr
                        (ref.as_non_null (struct.get $LuaTable $vals (local.get $t))) (local.get $i))))
              (then
                (call $hset_f (local.get $t) (local.get $i) (local.get $f))
                (return)))))))))
    (if (ref.is_null (call $tab_get_str (ref.as_non_null (local.get $mt))
                                        (ref.as_non_null (global.get $g_mkey_newindex))))
      (then (call $tab_set_f_hash_str (local.get $t) (local.get $k) (local.get $full) (local.get $f))
            (return)))
    (call $lua_tabset (local.get $tv) (local.get $k) (call $make_float (local.get $f))))
  ;; `t[<int>] = <f64>` (the miss path of the inline write): array part (marker
  ;; + farr) when it lands there, else $IMap / hash part; a metatable defers to
  ;; the generic setter.
  (func $lua_tabset_ik_f (param $tv anyref) (param $k i64) (param $f f64)
    (local $t (ref $LuaTable)) (local $hk i32)
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv)))
      (then (call $throw_lit (i32.const 200) (i32.const 24))))   ;; "attempt to index a value"
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (if (i32.eqz (ref.is_null (struct.get $LuaTable $meta (local.get $t))))
      (then (call $lua_tabset (local.get $tv) (call $make_int (local.get $k)) (call $make_float (local.get $f)))
            (return)))
    (local.set $hk (struct.get $LuaTable $own (local.get $t)))
    (if (i32.and (i32.eq (local.get $hk) (i32.const 2))
                 (i64.gt_u (i64.sub (local.get $k) (i64.const 1))
                           (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t)))))
      (then (return_call $imap_set_f (ref.cast (ref $IMap) (struct.get $LuaTable $shape (local.get $t)))
                                     (local.get $k) (local.get $f))))
    (if (call $tab_set_arr_f (local.get $t) (local.get $k) (local.get $f))
      (then (return)))
    ;; Reload $own: $tab_set_arr_f -> $arr_append -> $tab_demote may have created $IMap.
    (local.set $hk (struct.get $LuaTable $own (local.get $t)))
    (if (i32.eq (local.get $hk) (i32.const 2))
      (then (return_call $imap_set_f (ref.cast (ref $IMap) (struct.get $LuaTable $shape (local.get $t)))
                                     (local.get $k) (local.get $f))))
    (if (i32.and (i32.eqz (local.get $hk))
                 (i32.eqz (struct.get $Shape $n (struct.get $LuaTable $shape (local.get $t)))))
      (then (return_call $imap_set_f (call $tab_ensure_imap (local.get $t) (i32.const 2))
                                     (local.get $k) (local.get $f))))
    (if (i32.eq (local.get $hk) (i32.const 3)) (then (call $smap_demote (local.get $t))))
    (if (i32.eq (local.get $hk) (i32.const 4)) (then (call $omap_demote (local.get $t))))
    (call $tab_set_f_hash (local.get $t) (call $make_int (local.get $k)) (local.get $f)))
  (func $lua_tabset_ik_i (param $tv anyref) (param $k i64) (param $iv i64)
    (local $t (ref $LuaTable)) (local $hk i32)
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv)))
      (then (call $throw_lit (i32.const 200) (i32.const 24))))   ;; "attempt to index a value"
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (if (i32.eqz (ref.is_null (struct.get $LuaTable $meta (local.get $t))))
      (then (call $lua_tabset (local.get $tv) (call $make_int (local.get $k)) (call $make_int (local.get $iv)))
            (return)))
    (local.set $hk (struct.get $LuaTable $own (local.get $t)))
    ;; Fast path: $IMap with key past alen+1 skips $tab_set_arr_i completely.
    (if (i32.and (i32.eq (local.get $hk) (i32.const 2))
                 (i64.gt_u (i64.sub (local.get $k) (i64.const 1))
                           (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t)))))
      (then (return_call $imap_set_i (ref.cast (ref $IMap) (struct.get $LuaTable $shape (local.get $t)))
                                     (local.get $k) (local.get $iv))))
    (if (call $tab_set_arr_i (local.get $t) (local.get $k) (local.get $iv))
      (then (return)))
    ;; Reload $own: $tab_set_arr_i -> $arr_append -> $tab_demote may have created $IMap.
    (local.set $hk (struct.get $LuaTable $own (local.get $t)))
    (if (i32.eq (local.get $hk) (i32.const 2))
      (then (return_call $imap_set_i (ref.cast (ref $IMap) (struct.get $LuaTable $shape (local.get $t)))
                                     (local.get $k) (local.get $iv))))
    (if (i32.and (i32.eqz (local.get $hk))
                 (i32.eqz (struct.get $Shape $n (struct.get $LuaTable $shape (local.get $t)))))
      (then (return_call $imap_set_i (call $tab_ensure_imap (local.get $t) (i32.const 4))
                                     (local.get $k) (local.get $iv))))
    (if (i32.eq (local.get $hk) (i32.const 3)) (then (call $smap_demote (local.get $t))))
    (if (i32.eq (local.get $hk) (i32.const 4)) (then (call $omap_demote (local.get $t))))
    (call $tab_set_hash (local.get $t) (call $make_int (local.get $k)) (call $make_int (local.get $iv))))
  ;; `t[<int>] = nil`: direct leaf delete for $IMap without array-part overhead.
  (func $lua_tabset_ik_nil (param $tv anyref) (param $k i64)
    (local $t (ref $LuaTable))
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.and (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 2))
                     (i32.and (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
                              (i64.ge_u (i64.sub (local.get $k) (i64.const 1))
                                        (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t))))))
          (then (return_call $imap_del (ref.cast (ref $IMap) (struct.get $LuaTable $shape (local.get $t)))
                                       (local.get $k))))))
    (return_call $lua_tabset_ik (local.get $tv) (local.get $k) (ref.null any)))
  ;; `t[k] = <i64|f64>` with a dynamic key: unboxed store straight into dense $SMap
  ;; when t is a plain $SMap table and k is a string; generic fallback otherwise.
  (func $lua_tabset_i (param $tv anyref) (param $k anyref) (param $iv i64)
    (local $t (ref $LuaTable)) (local $sk (ref $LuaString)) (local $sm (ref $SMap))
    (local $idx (ref $IArr)) (local $ks (ref $StrCache)) (local $v32a (ref $IArr))
    (local $dead (ref null $LuaArr)) (local $sk2 (ref $LuaString))
    (local $h i32) (local $tl i32) (local $mask i32) (local $slot i32) (local $e i32) (local $pos i32)
    (local $ftomb i32) (local $iv32 i32) (local $used i32)
    (local $tk (ref $LuaTable)) (local $om (ref $OMap)) (local $oks (ref $EqArr)) (local $hk i32)
    (if (ref.test (ref i31) (local.get $k))
      (then (return_call $lua_tabset_ik_i (local.get $tv)
              (i64.extend_i32_s (i31.get_s (ref.cast (ref i31) (local.get $k)))) (local.get $iv))))
    (if (i32.and (ref.test (ref $LuaTable) (local.get $tv)) (ref.test (ref $LuaTable) (local.get $k)))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
          (then
            (local.set $hk (struct.get $LuaTable $own (local.get $t)))
            (local.set $tk (ref.cast (ref $LuaTable) (local.get $k)))
            (if (i32.eq (local.get $hk) (i32.const 4))
              (then
                (local.set $om (ref.cast (ref $OMap) (struct.get $LuaTable $shape (local.get $t))))
                (local.set $iv32 (i32.wrap_i64 (local.get $iv)))
                (if (i32.and (i32.eq (struct.get $OMap $vkind (local.get $om)) (i32.const 5))
                             (i64.eq (i64.extend_i32_s (local.get $iv32)) (local.get $iv)))
                  (then
                    (local.set $h (struct.get $LuaTable $id (local.get $tk)))
                    (local.set $h (i32.mul (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 16))) (i32.const 2146121005)))
                    (local.set $h (i32.mul (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 15))) (i32.const -2073254261)))
                    (local.set $h (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 16))))
                    (local.set $tl (i32.or (i32.and (local.get $h) (i32.const 2113929216)) (i32.const -2147483648)))
                    (local.set $mask (struct.get $OMap $mmask (local.get $om)))
                    (local.set $slot (i32.and (local.get $h) (local.get $mask)))
                    (local.set $idx (struct.get $OMap $sidx (local.get $om)))
                    (local.set $oks (struct.get $OMap $mkeys (local.get $om)))
                    (local.set $v32a (ref.as_non_null (struct.get $OMap $i32vals (local.get $om))))
                    (local.set $ftomb (i32.const -1))
                    (loop $opr
                      (local.set $e (array.get $IArr (local.get $idx) (local.get $slot)))
                      (if (i32.eqz (local.get $e))
                        (then
                          (local.set $pos (struct.get $OMap $sn (local.get $om)))
                          (if (i32.ge_u (local.get $pos) (array.len (local.get $oks)))
                            (then
                              (call $omap_grow_entries (local.get $om))
                              (local.set $oks (struct.get $OMap $mkeys (local.get $om)))
                              (local.set $v32a (ref.as_non_null (struct.get $OMap $i32vals (local.get $om))))))
                          (array.set $EqArr (local.get $oks) (local.get $pos) (local.get $tk))
                          (array.set $IArr (local.get $v32a) (local.get $pos) (local.get $iv32))
                          (local.set $dead (struct.get $OMap $dead (local.get $om)))
                          (if (i32.eqz (ref.is_null (local.get $dead)))
                            (then (array.set $LuaArr (ref.as_non_null (local.get $dead)) (local.get $pos) (i32.const 0))))
                          (struct.set $OMap $sn (local.get $om) (i32.add (local.get $pos) (i32.const 1)))
                          (struct.set $OMap $live (local.get $om) (i32.add (struct.get $OMap $live (local.get $om)) (i32.const 1)))
                          (local.set $e (i32.or (local.get $tl) (i32.add (local.get $pos) (i32.const 1))))
                          (if (i32.ge_s (local.get $ftomb) (i32.const 0))
                            (then
                              (array.set $IArr (local.get $idx) (local.get $ftomb) (local.get $e))
                              (return)))
                          (array.set $IArr (local.get $idx) (local.get $slot) (local.get $e))
                          (local.set $used (i32.add (struct.get $OMap $sused (local.get $om)) (i32.const 1)))
                          (struct.set $OMap $sused (local.get $om) (local.get $used))
                          (if (i32.gt_u (i32.mul (local.get $used) (i32.const 4))
                                        (i32.mul (i32.add (local.get $mask) (i32.const 1)) (i32.const 3)))
                            (then (call $omap_check_grow (local.get $om))))
                          (return)))
                      (if (i32.gt_s (local.get $e) (i32.const 0))
                        (then (if (i32.lt_s (local.get $ftomb) (i32.const 0)) (then (local.set $ftomb (local.get $slot)))))
                        (else
                          (if (i32.eqz (i32.and (i32.xor (local.get $e) (local.get $tl)) (i32.const -33554432)))
                            (then
                              (local.set $pos (i32.sub (i32.and (local.get $e) (i32.const 33554431)) (i32.const 1)))
                              (if (ref.eq (array.get $EqArr (local.get $oks) (local.get $pos)) (local.get $tk))
                                (then
                                  (array.set $IArr (local.get $v32a) (local.get $pos) (local.get $iv32))
                                  (return)))))))
                      (local.set $slot (i32.and (i32.add (local.get $slot) (i32.const 1)) (local.get $mask)))
                      (br $opr))))
                (return_call $omap_set_i (local.get $om) (local.get $tk) (local.get $iv))))
            (if (i32.and (i32.eqz (local.get $hk))
                         (i32.eqz (struct.get $Shape $n (struct.get $LuaTable $shape (local.get $t)))))
              (then (return_call $omap_set_i (call $tab_ensure_omap (local.get $t) (i32.const 4))
                                             (local.get $tk) (local.get $iv))))))))
    (if (i32.and (ref.test (ref $LuaTable) (local.get $tv)) (ref.test (ref $LuaString) (local.get $k)))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.and (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 3))
                     (ref.is_null (struct.get $LuaTable $meta (local.get $t))))
          (then
            (local.set $sk (ref.cast (ref $LuaString) (local.get $k)))
            (local.set $h (struct.get $LuaString $hash (local.get $sk)))
            (if (i32.eqz (local.get $h))
              (then (local.set $h (call $str_hash_compute (local.get $sk)))))
            (local.set $sm (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t))))
            (local.set $iv32 (i32.wrap_i64 (local.get $iv)))
            (if (i32.and (i32.eq (struct.get $SMap $vkind (local.get $sm)) (i32.const 5))
                         (i64.eq (i64.extend_i32_s (local.get $iv32)) (local.get $iv)))
              (then
                (local.set $tl (i32.or (i32.and (local.get $h) (i32.const 2113929216)) (i32.const -2147483648)))
                (local.set $mask (struct.get $SMap $mmask (local.get $sm)))
                (local.set $slot (i32.and (local.get $h) (local.get $mask)))
                (local.set $idx (struct.get $SMap $sidx (local.get $sm)))
                (local.set $ks (struct.get $SMap $mkeys (local.get $sm)))
                (local.set $v32a (ref.as_non_null (struct.get $SMap $i32vals (local.get $sm))))
                (local.set $ftomb (i32.const -1))
                (loop $pr
                  (local.set $e (array.get $IArr (local.get $idx) (local.get $slot)))
                  (if (i32.eqz (local.get $e))
                    (then
                      (local.set $pos (struct.get $SMap $sn (local.get $sm)))
                      (if (i32.ge_u (local.get $pos) (array.len (local.get $ks)))
                        (then
                          (call $smap_grow_entries (local.get $sm))
                          (local.set $ks (struct.get $SMap $mkeys (local.get $sm)))
                          (local.set $v32a (ref.as_non_null (struct.get $SMap $i32vals (local.get $sm))))))
                      (array.set $StrCache (local.get $ks) (local.get $pos) (local.get $sk))
                      (array.set $IArr (local.get $v32a) (local.get $pos) (local.get $iv32))
                      (local.set $dead (struct.get $SMap $dead (local.get $sm)))
                      (if (i32.eqz (ref.is_null (local.get $dead)))
                        (then (array.set $LuaArr (ref.as_non_null (local.get $dead)) (local.get $pos) (i32.const 0))))
                      (struct.set $SMap $sn (local.get $sm) (i32.add (local.get $pos) (i32.const 1)))
                      (struct.set $SMap $live (local.get $sm) (i32.add (struct.get $SMap $live (local.get $sm)) (i32.const 1)))
                      (local.set $e (i32.or (local.get $tl) (i32.add (local.get $pos) (i32.const 1))))
                      (if (i32.ge_s (local.get $ftomb) (i32.const 0))
                        (then
                          (array.set $IArr (local.get $idx) (local.get $ftomb) (local.get $e))
                          (return)))
                      (array.set $IArr (local.get $idx) (local.get $slot) (local.get $e))
                      (local.set $used (i32.add (struct.get $SMap $sused (local.get $sm)) (i32.const 1)))
                      (struct.set $SMap $sused (local.get $sm) (local.get $used))
                      (if (i32.ge_u (i32.shl (i32.add (local.get $used) (i32.const 1)) (i32.const 1))
                                    (i32.add (local.get $mask) (i32.const 1)))
                        (then (call $smap_rehash (local.get $sm))))
                      (return)))
                  (if (i32.eqz (i32.and (i32.xor (local.get $e) (local.get $tl)) (i32.const -33554432)))
                    (then
                      (local.set $pos (i32.sub (i32.and (local.get $e) (i32.const 33554431)) (i32.const 1)))
                      (local.set $sk2 (ref.as_non_null (array.get $StrCache (local.get $ks) (local.get $pos))))
                      (if (if (result i32) (ref.eq (local.get $sk2) (local.get $sk))
                            (then (i32.const 1))
                            (else (if (result i32) (i32.eq (struct.get $LuaString $hash (local.get $sk2)) (local.get $h))
                              (then (call $str_eq (local.get $sk2) (local.get $sk)))
                              (else (i32.const 0)))))
                        (then
                          (array.set $IArr (local.get $v32a) (local.get $pos) (local.get $iv32))
                          (return)))))
                  (if (i32.and (i32.gt_s (local.get $e) (i32.const 0)) (i32.lt_s (local.get $ftomb) (i32.const 0)))
                    (then (local.set $ftomb (local.get $slot))))
                  (local.set $slot (i32.and (i32.add (local.get $slot) (i32.const 1)) (local.get $mask)))
                  (br $pr))))
            (return_call $smap_set_i_h (local.get $sm) (local.get $sk) (local.get $h) (local.get $iv))))))
    (call $lua_tabset (local.get $tv) (local.get $k) (call $make_int (local.get $iv))))
  (func $lua_tabset_f (param $tv anyref) (param $k anyref) (param $fv f64)
    (local $t (ref $LuaTable)) (local $sk (ref $LuaString)) (local $hk i32)
    (if (ref.test (ref i31) (local.get $k))
      (then (return_call $lua_tabset_ik_f (local.get $tv)
              (i64.extend_i32_s (i31.get_s (ref.cast (ref i31) (local.get $k)))) (local.get $fv))))
    (if (i32.and (ref.test (ref $LuaTable) (local.get $tv)) (ref.test (ref $LuaTable) (local.get $k)))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
          (then
            (local.set $hk (struct.get $LuaTable $own (local.get $t)))
            (if (i32.eq (local.get $hk) (i32.const 4))
              (then (return_call $omap_set_f (ref.cast (ref $OMap) (struct.get $LuaTable $shape (local.get $t)))
                                             (ref.cast (ref $LuaTable) (local.get $k)) (local.get $fv))))
            (if (i32.and (i32.eqz (local.get $hk))
                         (i32.eqz (struct.get $Shape $n (struct.get $LuaTable $shape (local.get $t)))))
              (then (return_call $omap_set_f (call $tab_ensure_omap (local.get $t) (i32.const 2))
                                             (ref.cast (ref $LuaTable) (local.get $k)) (local.get $fv))))))))
    (if (i32.and (ref.test (ref $LuaTable) (local.get $tv)) (ref.test (ref $LuaString) (local.get $k)))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.and (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 3))
                     (ref.is_null (struct.get $LuaTable $meta (local.get $t))))
          (then
            (local.set $sk (ref.cast (ref $LuaString) (local.get $k)))
            (return_call $smap_set_f_h (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t)))
                                      (local.get $sk) (call $str_hash (local.get $sk)) (local.get $fv))))))
    (call $lua_tabset (local.get $tv) (local.get $k) (call $make_float (local.get $fv))))

  ;; Cell loads: (tag, i64, f64, boxed) for a maybe-typed consumer — an
  ;; unboxed float slot yields tag 2 with no allocation; anything else is
  ;; classified by $unbox_num.
  (func $lua_index_sk_cell (param $tv anyref) (param $k (ref $LuaString)) (param $line i32)
                           (result i32 i64 f64 anyref)
    (local $t (ref $LuaTable)) (local $v anyref) (local $i i32) (local $full i32)
    (local $hk i32) (local $tag i32) (local $iv i64) (local $fv f64)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (local.set $full (struct.get $LuaString $hash (local.get $k)))
        (local.set $hk (struct.get $LuaTable $own (local.get $t)))
        (if (i32.eq (local.get $hk) (i32.const 3))
          (then
            (call $smap_get_cell_h (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t)))
                                   (local.get $k) (local.get $full))
            (local.set $v) (local.set $fv) (local.set $iv) (local.set $tag)
            (if (i32.or (local.get $tag) (i32.eqz (ref.is_null (local.get $v))))
              (then (return (local.get $tag) (local.get $iv) (local.get $fv) (local.get $v))))
            (local.set $v (call $tab_get_miss_str (local.get $t) (local.get $k) (local.get $full) (i32.const 64)))
            (call $unbox_num (local.get $v)) (local.get $v) (return)))
        (if (i32.lt_u (local.get $hk) (i32.const 2))
          (then
            (local.set $i (call $tab_find_str (local.get $t) (local.get $k) (local.get $full)))
            (if (i32.ge_s (local.get $i) (i32.const 0))
              (then
                (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $vals (local.get $t)))
                                               (local.get $i)))
                (if (ref.test (ref $LMark) (local.get $v))
                  (then (local.set $v (call $layout_get (local.get $t) (local.get $v)))))
                (if (ref.test (ref $FMark) (local.get $v))
                  (then
                    (i32.const 2) (i64.const 0)
                    (array.get $FArr (ref.as_non_null (struct.get $LuaTable $fvals (local.get $t))) (local.get $i))
                    (ref.null any)
                    (return)))
                (if (i32.eqz (ref.is_null (local.get $v)))
                  (then (call $unbox_num (local.get $v)) (local.get $v) (return)))))))
        (local.set $v (call $tab_get_miss_str (local.get $t) (local.get $k) (local.get $full) (i32.const 64)))
        (call $unbox_num (local.get $v)) (local.get $v) (return)))
    (local.set $v (call $lua_index (local.get $tv) (local.get $k) (local.get $line)))
    (call $unbox_num (local.get $v)) (local.get $v))
  ;; Dynamic-key cell load: reads unboxed i32/i64/f64 straight from dense $SMap inline.
  (func $lua_index_cell (param $tv anyref) (param $k anyref) (param $line i32) (result i32 i64 f64 anyref)
    (local $t (ref $LuaTable)) (local $sk (ref $LuaString)) (local $sk2 (ref $LuaString))
    (local $sm (ref $SMap)) (local $idx (ref $IArr)) (local $ks (ref $StrCache))
    (local $h i32) (local $tl i32) (local $mask i32) (local $slot i32) (local $e i32) (local $pos i32)
    (local $v anyref) (local $om (ref $OMap)) (local $oks (ref $EqArr)) (local $tk (ref $LuaTable))
    (if (ref.test (ref i31) (local.get $k))
      (then (return_call $lua_index_ik_cell (local.get $tv)
        (i64.extend_i32_s (i31.get_s (ref.cast (ref i31) (local.get $k)))) (local.get $line))))
    (if (i32.and (ref.test (ref $LuaTable) (local.get $tv)) (ref.test (ref $LuaTable) (local.get $k)))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 4))
          (then
            (local.set $tk (ref.cast (ref $LuaTable) (local.get $k)))
            (local.set $h (struct.get $LuaTable $id (local.get $tk)))
            (local.set $h (i32.mul (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 16))) (i32.const 2146121005)))
            (local.set $h (i32.mul (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 15))) (i32.const -2073254261)))
            (local.set $h (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 16))))
            (local.set $om (ref.cast (ref $OMap) (struct.get $LuaTable $shape (local.get $t))))
            (local.set $tl (i32.or (i32.and (local.get $h) (i32.const 2113929216)) (i32.const -2147483648)))
            (local.set $mask (struct.get $OMap $mmask (local.get $om)))
            (local.set $slot (i32.and (local.get $h) (local.get $mask)))
            (local.set $idx (struct.get $OMap $sidx (local.get $om)))
            (local.set $oks (struct.get $OMap $mkeys (local.get $om)))
            (block $omiss (loop $opr
              (local.set $e (array.get $IArr (local.get $idx) (local.get $slot)))
              (br_if $omiss (i32.eqz (local.get $e)))
              (if (i32.eqz (i32.and (i32.xor (local.get $e) (local.get $tl)) (i32.const -33554432)))
                (then
                  (local.set $pos (i32.sub (i32.and (local.get $e) (i32.const 33554431)) (i32.const 1)))
                  (if (ref.eq (array.get $EqArr (local.get $oks) (local.get $pos)) (local.get $tk))
                    (then
                      (if (i32.eq (struct.get $OMap $vkind (local.get $om)) (i32.const 5))
                        (then (return (i32.const 1)
                          (i64.extend_i32_s (array.get $IArr (ref.as_non_null (struct.get $OMap $i32vals (local.get $om))) (local.get $pos)))
                          (f64.const 0) (ref.null any))))
                      (return_call $omap_val_cell (local.get $om) (local.get $pos))))))
              (local.set $slot (i32.and (i32.add (local.get $slot) (i32.const 1)) (local.get $mask)))
              (br $opr)))
            (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
              (then (return (i32.const 0) (i64.const 0) (f64.const 0) (ref.null any))))))))
    (if (i32.and (ref.test (ref $LuaTable) (local.get $tv)) (ref.test (ref $LuaString) (local.get $k)))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 3))
          (then
            (local.set $sk (ref.cast (ref $LuaString) (local.get $k)))
            (local.set $h (struct.get $LuaString $hash (local.get $sk)))
            (if (i32.eqz (local.get $h))
              (then (local.set $h (call $str_hash_compute (local.get $sk)))))
            (local.set $sm (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t))))
            (local.set $tl (i32.or (i32.and (local.get $h) (i32.const 2113929216)) (i32.const -2147483648)))
            (local.set $mask (struct.get $SMap $mmask (local.get $sm)))
            (local.set $slot (i32.and (local.get $h) (local.get $mask)))
            (local.set $idx (struct.get $SMap $sidx (local.get $sm)))
            (local.set $ks (struct.get $SMap $mkeys (local.get $sm)))
            (block $miss (loop $pr
              (local.set $e (array.get $IArr (local.get $idx) (local.get $slot)))
              (br_if $miss (i32.eqz (local.get $e)))
              (if (i32.eqz (i32.and (i32.xor (local.get $e) (local.get $tl)) (i32.const -33554432)))
                (then
                  (local.set $pos (i32.sub (i32.and (local.get $e) (i32.const 33554431)) (i32.const 1)))
                  (local.set $sk2 (ref.as_non_null (array.get $StrCache (local.get $ks) (local.get $pos))))
                  (if (if (result i32) (ref.eq (local.get $sk2) (local.get $sk))
                        (then (i32.const 1))
                        (else (if (result i32) (i32.eq (struct.get $LuaString $hash (local.get $sk2)) (local.get $h))
                          (then (call $str_eq (local.get $sk2) (local.get $sk)))
                          (else (i32.const 0)))))
                    (then
                      (if (i32.eq (struct.get $SMap $vkind (local.get $sm)) (i32.const 5))
                        (then (return (i32.const 1)
                          (i64.extend_i32_s (array.get $IArr (ref.as_non_null (struct.get $SMap $i32vals (local.get $sm))) (local.get $pos)))
                          (f64.const 0) (ref.null any))))
                      (return_call $smap_val_cell (local.get $sm) (local.get $pos))))))
              (local.set $slot (i32.and (i32.add (local.get $slot) (i32.const 1)) (local.get $mask)))
              (br $pr)))
            (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
              (then (return (i32.const 0) (i64.const 0) (f64.const 0) (ref.null any))))))))
    (local.set $v (call $lua_index (local.get $tv) (local.get $k) (local.get $line)))
    (call $unbox_num (local.get $v)) (local.get $v))
  ;; Zero-alloc lookup `t[literal_str .. int]` into a dense $SMap (returns cell).
  (func $lua_index_cell_si (param $tv anyref) (param $pre (ref $LuaString)) (param $iv i64) (param $line i32)
                            (result i32 i64 f64 anyref)
    (local $t (ref $LuaTable)) (local $sm (ref $SMap)) (local $idx (ref $IArr)) (local $ks (ref $StrCache))
    (local $pb (ref $LuaArr)) (local $buf (ref $LuaArr)) (local $b2 (ref null $LuaArr)) (local $b2n (ref $LuaArr))
    (local $sk2 (ref $LuaString))
    (local $np i32) (local $dpos i32) (local $nd i32) (local $tot i32)
    (local $h i32) (local $tl i32) (local $mask i32) (local $slot i32) (local $e i32) (local $pos i32)
    (local $i i32)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 3))
          (then
            (local.set $pb (ref.as_non_null (struct.get $LuaString $bytes (local.get $pre))))
            (local.set $np (array.len (local.get $pb)))
            (local.set $dpos (call $int_write_kbuf (local.get $iv)))
            (local.set $nd (i32.sub (i32.const 64) (local.get $dpos)))
            (local.set $tot (i32.add (local.get $np) (local.get $nd)))
            (local.set $buf (global.get $g_kbuf))
            ;; FNV-1a over prefix then digits
            (local.set $h (i32.const -2128831035))
            (local.set $i (i32.const 0))
            (block $hp (loop $lp1
              (br_if $hp (i32.ge_u (local.get $i) (local.get $np)))
              (local.set $h (i32.mul (i32.xor (local.get $h) (array.get_u $LuaArr (local.get $pb) (local.get $i)))
                                     (i32.const 16777619)))
              (local.set $i (i32.add (local.get $i) (i32.const 1)))
              (br $lp1)))
            (local.set $i (local.get $dpos))
            (block $hd (loop $lp2
              (br_if $hd (i32.ge_u (local.get $i) (i32.const 64)))
              (local.set $h (i32.mul (i32.xor (local.get $h) (array.get_u $LuaArr (local.get $buf) (local.get $i)))
                                     (i32.const 16777619)))
              (local.set $i (i32.add (local.get $i) (i32.const 1)))
              (br $lp2)))
            (if (i32.eqz (local.get $h)) (then (local.set $h (i32.const 1))))
            (local.set $sm (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t))))
            (local.set $tl (i32.or (i32.and (local.get $h) (i32.const 2113929216)) (i32.const -2147483648)))
            (local.set $mask (struct.get $SMap $mmask (local.get $sm)))
            (local.set $slot (i32.and (local.get $h) (local.get $mask)))
            (local.set $idx (struct.get $SMap $sidx (local.get $sm)))
            (local.set $ks (struct.get $SMap $mkeys (local.get $sm)))
            (block $miss (loop $pr
              (local.set $e (array.get $IArr (local.get $idx) (local.get $slot)))
              (br_if $miss (i32.eqz (local.get $e)))
              (if (i32.eqz (i32.and (i32.xor (local.get $e) (local.get $tl)) (i32.const -33554432)))
                (then
                  (local.set $pos (i32.sub (i32.and (local.get $e) (i32.const 33554431)) (i32.const 1)))
                  (local.set $sk2 (ref.as_non_null (array.get $StrCache (local.get $ks) (local.get $pos))))
                  (if (i32.eq (struct.get $LuaString $hash (local.get $sk2)) (local.get $h))
                    (then
                      (local.set $b2 (struct.get $LuaString $bytes (local.get $sk2)))
                      (if (i32.eqz (ref.is_null (local.get $b2)))
                        (then
                          (local.set $b2n (ref.as_non_null (local.get $b2)))
                          (if (i32.eq (array.len (local.get $b2n)) (local.get $tot))
                            (then
                              (block $neq
                                (local.set $i (i32.const 0))
                                (block $eq1 (loop $c1
                                  (br_if $eq1 (i32.ge_u (local.get $i) (local.get $np)))
                                  (br_if $neq (i32.ne (array.get_u $LuaArr (local.get $b2n) (local.get $i))
                                                      (array.get_u $LuaArr (local.get $pb) (local.get $i))))
                                  (local.set $i (i32.add (local.get $i) (i32.const 1)))
                                  (br $c1)))
                                (local.set $i (i32.const 0))
                                (block $eq2 (loop $c2
                                  (br_if $eq2 (i32.ge_u (local.get $i) (local.get $nd)))
                                  (br_if $neq (i32.ne
                                    (array.get_u $LuaArr (local.get $b2n) (i32.add (local.get $np) (local.get $i)))
                                    (array.get_u $LuaArr (local.get $buf) (i32.add (local.get $dpos) (local.get $i)))))
                                  (local.set $i (i32.add (local.get $i) (i32.const 1)))
                                  (br $c2)))
                                (if (i32.eq (struct.get $SMap $vkind (local.get $sm)) (i32.const 5))
                                  (then (return (i32.const 1)
                                    (i64.extend_i32_s (array.get $IArr (ref.as_non_null (struct.get $SMap $i32vals (local.get $sm))) (local.get $pos)))
                                    (f64.const 0) (ref.null any))))
                                (return_call $smap_val_cell (local.get $sm) (local.get $pos)))))))))))
              (local.set $slot (i32.and (i32.add (local.get $slot) (i32.const 1)) (local.get $mask)))
              (br $pr)))
            (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
              (then (return (i32.const 0) (i64.const 0) (f64.const 0) (ref.null any))))))))
    (return_call $lua_index_cell (local.get $tv) (call $str_concat_si (local.get $pre) (local.get $iv)) (local.get $line)))
  (func $lua_index_ik_cell (param $tv anyref) (param $k i64) (param $line i32) (result i32 i64 f64 anyref)
    (local $t (ref $LuaTable)) (local $v anyref) (local $i i32) (local $ak i32)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.and (i64.ge_s (local.get $k) (i64.const 1))
                     (i64.le_s (local.get $k) (i64.extend_i32_s (struct.get $LuaTable $alen (local.get $t)))))
          (then
            (local.set $i (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))
            (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
            (if (i32.eq (local.get $ak) (i32.const 1))
              (then (return_call $fslot_cell
                (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i)))))
            (if (i32.eq (local.get $ak) (i32.const 2))
              (then
                (i32.const 1)
                (array.get $I64Arr (ref.as_non_null (struct.get $LuaTable $iarr (local.get $t))) (local.get $i))
                (f64.const 0) (ref.null any)
                (return)))
            (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i)))
            (if (ref.test (ref $FMark) (local.get $v))
              (then
                (i32.const 2) (i64.const 0)
                (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i))
                (ref.null any)
                (return)))
            (if (i32.eqz (ref.is_null (local.get $v)))
              (then (call $unbox_num (local.get $v)) (local.get $v) (return)))))))
    (local.set $v (call $lua_index_ik_slow (local.get $tv) (local.get $k) (local.get $line)))
    (call $unbox_num (local.get $v)) (local.get $v))
  ;; The slow path of an inline `t[<int>]` cell read (src/codegen/arrays.c):
  ;; the codegen has already probed the array part.
  (func $lua_index_ik_cell_slow (param $tv anyref) (param $k i64) (param $line i32) (result i32 i64 f64 anyref)
    (local $t (ref $LuaTable)) (local $hk i32) (local $v anyref) (local $tag i32) (local $iv i64) (local $fv f64)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (local.set $hk (struct.get $LuaTable $own (local.get $t)))
        (if (i32.eq (local.get $hk) (i32.const 2))
          (then
            (call $imap_get_cell (ref.cast (ref $IMap) (struct.get $LuaTable $shape (local.get $t))) (local.get $k))
            (local.set $v) (local.set $fv) (local.set $iv) (local.set $tag)
            (if (i32.or (local.get $tag) (i32.eqz (ref.is_null (local.get $v))))
              (then (return (local.get $tag) (local.get $iv) (local.get $fv) (local.get $v))))
            (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
              (then (return (i32.const 0) (i64.const 0) (f64.const 0) (ref.null any))))))
        (if (i32.and (i32.eq (local.get $hk) (i32.const 3))
                     (ref.is_null (struct.get $LuaTable $meta (local.get $t))))
          (then (return (i32.const 0) (i64.const 0) (f64.const 0) (ref.null any))))))
    (local.set $v (call $lua_index_ik_slow (local.get $tv) (local.get $k) (local.get $line)))
    (call $unbox_num (local.get $v)) (local.get $v))
  (func $lua_index_mk_cell (param $tv anyref) (param $tag i32) (param $ki i64) (param $kf f64)
                           (param $kb anyref) (param $line i32) (result i32 i64 f64 anyref)
    (local $v anyref)
    (if (i32.eq (local.get $tag) (i32.const 1))
      (then (return_call $lua_index_ik_cell (local.get $tv) (local.get $ki) (local.get $line))))
    (local.set $v (call $lua_index (local.get $tv)
      (call $box_num (local.get $tag) (local.get $ki) (local.get $kf) (local.get $kb)) (local.get $line)))
    (call $unbox_num (local.get $v)) (local.get $v))

  ;; Maybe-typed key (docs/design/22): the cell's (tag, i64, f64, boxed) —
  ;; an int key takes the raw-i64 fast path, anything else boxes and goes
  ;; generic. Boxing only happens on the slow path.
  (func $lua_index_mk (param $tv anyref) (param $tag i32) (param $ki i64) (param $kf f64)
                      (param $kb anyref) (param $line i32) (result anyref)
    (if (i32.eq (local.get $tag) (i32.const 1))
      (then (return (call $lua_index_ik (local.get $tv) (local.get $ki) (local.get $line)))))
    (call $lua_index (local.get $tv)
      (call $box_num (local.get $tag) (local.get $ki) (local.get $kf) (local.get $kb))
      (local.get $line)))
  (func $lua_tabset_mk (param $tv anyref) (param $tag i32) (param $ki i64) (param $kf f64)
                       (param $kb anyref) (param $v anyref)
    (if (i32.eq (local.get $tag) (i32.const 1))
      (then (call $lua_tabset_ik (local.get $tv) (local.get $ki) (local.get $v)) (return)))
    (call $lua_tabset (local.get $tv)
      (call $box_num (local.get $tag) (local.get $ki) (local.get $kf) (local.get $kb))
      (local.get $v)))

  ;; `t[k]` read with an unboxed integer key (the int case of $lua_index_mk;
  ;; codegen probes the array part inline and calls $lua_index_ik_slow). A
  ;; value present in the array part returns directly, with no key boxing;
  ;; everything else takes $lua_index_ik_slow.
  ;; Speculated element reads (src/codegen/stmt.c, restartable versions of
  ;; loops): t[k] as a float when t is a table whose array part holds one at
  ;; k; else the loop runs the iteration again in its generic version. A
  ;; check leaves the element unboxed (the $g_fmark marker and the f64 in
  ;; $farr, as the unboxed writers store it), so a read the check covers is
  ;; one $farr load ($spec_f_get). $g_spec_every (codegen's --spec-fail=N,
  ;; for testing) makes every Nth check fail anyway.
  (global $g_spec_n (mut i32) (i32.const 0))
  (func $spec_inject (result i32)
    (global.set $g_spec_n (i32.add (global.get $g_spec_n) (i32.const 1)))
    (if (i32.ge_u (global.get $g_spec_n) (global.get $g_spec_every))
      (then (global.set $g_spec_n (i32.const 0)) (return (i32.const 1))))
    (i32.const 0))
  ;; Is t[k] a float in t's array part? Unboxes a boxed one in place.
  (func $spec_norm (param $tv anyref) (param $k i64) (result i32)
    (local $t (ref $LuaTable)) (local $i i32) (local $v anyref) (local $ak i32)
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))) (then (return (i32.const 0))))
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    ;; 1 <= k <= alen
    (if (i64.ge_u (i64.sub (local.get $k) (i64.const 1)) (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t))))
      (then (return (i32.const 0))))
    (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
    (if (i32.eq (local.get $ak) (i32.const 1)) (then (return (i32.const 1))))
    (if (local.get $ak) (then (return (i32.const 0))))
    (local.set $i (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))
    (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i)))
    (if (ref.test (ref $FMark) (local.get $v)) (then (return (i32.const 1))))
    (if (i32.eqz (ref.test (ref $LuaFloat) (local.get $v))) (then (return (i32.const 0))))
    (array.set $FArr (call $farr_ensure (local.get $t)) (local.get $i)
      (struct.get $LuaFloat $v (ref.cast (ref $LuaFloat) (local.get $v))))
    (array.set $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i) (global.get $g_fmark))
    (i32.const 1))
  (func $spec_f_ok (param $tv anyref) (param $k i64) (result i32)
    (local $t (ref $LuaTable)) (local $ak i32)
    (if (global.get $g_spec_every) (then (if (call $spec_inject) (then (return (i32.const 0))))))
    ;; the common case, small enough to inline: dense float or unboxed float
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i64.lt_u (i64.sub (local.get $k) (i64.const 1)) (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t))))
          (then
            (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
            (if (i32.eq (local.get $ak) (i32.const 1))
              (then (return (i32.eqz (call $ftag_is (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t)))
                                                                     (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1)))))))))
            (if (i32.eqz (local.get $ak))
              (then (if (ref.test (ref $FMark) (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t)))
                                                                  (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1)))))
                      (then (return (i32.const 1))))))))))
    (call $spec_norm (local.get $tv) (local.get $k)))
  (func $spec_f (param $tv anyref) (param $k i64) (result f64 i32)
    (local $t (ref $LuaTable)) (local $i i32) (local $ak i32)
    (if (global.get $g_spec_every) (then (if (call $spec_inject) (then (return (f64.const 0) (i32.const 0))))))
    (block $slow
      (br_if $slow (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))))
      (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
      (br_if $slow (i64.ge_u (i64.sub (local.get $k) (i64.const 1))
                             (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t)))))
      (local.set $i (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))
      (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
      (if (i32.eq (local.get $ak) (i32.const 1))
        (then (return (call $fslot_strict (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i))))))
      (br_if $slow (local.get $ak))
      (br_if $slow (i32.eqz (ref.test (ref $FMark)
        (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i)))))
      (return (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i))
              (i32.const 1)))
    (if (call $spec_norm (local.get $tv) (local.get $k))
      (then (return (call $spec_f_get (local.get $tv) (local.get $k)) (i32.const 1))))
    (f64.const 0) (i32.const 0))
  ;; A read a check covers: an unboxed float in t's array part.
  (func $spec_f_get (param $tv anyref) (param $k i64) (result f64)
    (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (ref.cast (ref $LuaTable) (local.get $tv))))
                     (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1)))))
  ;; A lenient float read (stmt.c, spec_expr): an operand of arithmetic that
  ;; makes a float of it anyway, so an integer element (exactly convertible,
  ;; |i| <= 2^53) reads as its f64 too.
  (func $spec_fl_conv (param $v anyref) (result f64 i32)
    (local $i i64)
    (if (ref.test (ref i31) (local.get $v))
      (then (return (f64.convert_i32_s (i31.get_s (ref.cast (ref i31) (local.get $v)))) (i32.const 1))))
    (if (ref.test (ref $LuaFloat) (local.get $v))
      (then (return (struct.get $LuaFloat $v (ref.cast (ref $LuaFloat) (local.get $v))) (i32.const 1))))
    (if (ref.test (ref $LuaInt) (local.get $v))
      (then
        (local.set $i (struct.get $LuaInt $v (ref.cast (ref $LuaInt) (local.get $v))))
        (if (i64.le_u (i64.add (local.get $i) (i64.const 9007199254740992)) (i64.const 18014398509481984))
          (then (return (f64.convert_i64_s (local.get $i)) (i32.const 1))))))
    (f64.const 0) (i32.const 0))
  (func $spec_fl (param $tv anyref) (param $k i64) (result f64 i32)
    (local $t (ref $LuaTable)) (local $i i32) (local $v anyref) (local $ak i32) (local $iv i64)
    (if (global.get $g_spec_every) (then (if (call $spec_inject) (then (return (f64.const 0) (i32.const 0))))))
    (block $no
      (br_if $no (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))))
      (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
      (br_if $no (i64.ge_u (i64.sub (local.get $k) (i64.const 1))
                           (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t)))))
      (local.set $i (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))
      (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
      (if (i32.eq (local.get $ak) (i32.const 1))
        (then (return (call $fslot_num (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i)))
                      (i32.const 1))))
      (if (i32.eq (local.get $ak) (i32.const 2))
        (then
          (local.set $iv (array.get $I64Arr (ref.as_non_null (struct.get $LuaTable $iarr (local.get $t))) (local.get $i)))
          (if (i64.le_u (i64.add (local.get $iv) (i64.const 9007199254740992)) (i64.const 18014398509481984))
            (then (return (f64.convert_i64_s (local.get $iv)) (i32.const 1))))
          (return (f64.const 0) (i32.const 0))))
      (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i)))
      (if (ref.test (ref $FMark) (local.get $v))
        (then (return (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i))
                      (i32.const 1))))
      (return (call $spec_fl_slow (local.get $tv) (local.get $k) (local.get $v))))
    (f64.const 0) (i32.const 0))
  ;; Not unboxed yet: a boxed float is unboxed in place (as $spec_norm
  ;; does), an integer converted.
  (func $spec_fl_slow (param $tv anyref) (param $k i64) (param $v anyref) (result f64 i32)
    (if (ref.test (ref $LuaFloat) (local.get $v))
      (then (drop (call $spec_norm (local.get $tv) (local.get $k)))
            (return (struct.get $LuaFloat $v (ref.cast (ref $LuaFloat) (local.get $v))) (i32.const 1))))
    (call $spec_fl_conv (local.get $v)))
  (func $spec_fl_ok (param $tv anyref) (param $k i64) (result i32)
    (local $t (ref $LuaTable)) (local $ok i32) (local $ak i32)
    (if (global.get $g_spec_every) (then (if (call $spec_inject) (then (return (i32.const 0))))))
    ;; the common case, small enough to inline: dense float or unboxed float
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i64.lt_u (i64.sub (local.get $k) (i64.const 1)) (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t))))
          (then
            (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
            (if (i32.eq (local.get $ak) (i32.const 1)) (then (return (i32.const 1))))
            (if (i32.eqz (local.get $ak))
              (then (if (ref.test (ref $FMark) (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t)))
                                                                  (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1)))))
                      (then (return (i32.const 1))))))))))
    (call $spec_fl (local.get $tv) (local.get $k))
    (local.set $ok)
    (drop)
    (local.get $ok))
  (func $spec_fl_get (param $tv anyref) (param $k i64) (result f64)
    (local $t (ref $LuaTable)) (local $i i32) (local $v anyref) (local $ak i32)
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (local.set $i (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))
    (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
    (if (i32.eq (local.get $ak) (i32.const 1))
      (then (return (call $fslot_num (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i))))))
    (if (i32.eq (local.get $ak) (i32.const 2))
      (then (return (f64.convert_i64_s (array.get $I64Arr (ref.as_non_null (struct.get $LuaTable $iarr (local.get $t))) (local.get $i))))))
    (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i)))
    (if (ref.test (ref $FMark) (local.get $v))
      (then (return (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i)))))
    (call $spec_fl_conv (local.get $v))
    (drop))
  (func $spec_fl_valid (param $tv anyref) (param $k i64) (result i32)
    (local $t (ref $LuaTable)) (local $i i32) (local $v anyref) (local $ak i32) (local $iv i64)
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))) (then (return (i32.const 0))))
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (if (i64.ge_u (i64.sub (local.get $k) (i64.const 1)) (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t))))
      (then (return (i32.const 0))))
    (local.set $i (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))
    (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
    (if (i32.eq (local.get $ak) (i32.const 1)) (then (return (i32.const 1))))
    (if (i32.eq (local.get $ak) (i32.const 2))
      (then
        (local.set $iv (array.get $I64Arr (ref.as_non_null (struct.get $LuaTable $iarr (local.get $t))) (local.get $i)))
        (return (i64.le_u (i64.add (local.get $iv) (i64.const 9007199254740992)) (i64.const 18014398509481984)))))
    (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i)))
    (if (ref.test (ref $FMark) (local.get $v)) (then (return (i32.const 1))))
    (call $spec_fl_conv (local.get $v))
    (local.set $i)
    (drop)
    (local.get $i))
  ;; The same for an integer: t[k] an integer in t's array part (dense iarr,
  ;; i31, or a boxed one), read as an i64.
  (func $spec_i (param $tv anyref) (param $k i64) (result i64 i32)
    (local $t (ref $LuaTable)) (local $v anyref) (local $ak i32) (local $i i32) (local $f f64)
    (if (global.get $g_spec_every) (then (if (call $spec_inject) (then (return (i64.const 0) (i32.const 0))))))
    (block $no
      (br_if $no (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))))
      (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
      (br_if $no (i64.ge_u (i64.sub (local.get $k) (i64.const 1))
                           (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t)))))
      (local.set $i (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))
      (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
      (if (i32.eq (local.get $ak) (i32.const 2))
        (then (return (array.get $I64Arr (ref.as_non_null (struct.get $LuaTable $iarr (local.get $t))) (local.get $i))
                      (i32.const 1))))
      (if (i32.eq (local.get $ak) (i32.const 1))
        (then
          (local.set $f (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i)))
          (br_if $no (i32.eqz (call $ftag_is (local.get $f))))
          (return (call $ftag_dec (local.get $f)) (i32.const 1))))
      (br_if $no (local.get $ak))
      (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i)))
      (if (ref.test (ref i31) (local.get $v))
        (then (return (i64.extend_i32_s (i31.get_s (ref.cast (ref i31) (local.get $v)))) (i32.const 1))))
      (br_if $no (i32.eqz (ref.test (ref $LuaInt) (local.get $v))))
      (return (struct.get $LuaInt $v (ref.cast (ref $LuaInt) (local.get $v))) (i32.const 1)))
    (i64.const 0) (i32.const 0))
  (func $spec_i_ok (param $tv anyref) (param $k i64) (result i32)
    (local $ok i32)
    (call $spec_i (local.get $tv) (local.get $k))
    (local.set $ok)
    (drop)
    (local.get $ok))
  (func $spec_i_get (param $tv anyref) (param $k i64) (result i64)
    (local $t (ref $LuaTable)) (local $v anyref) (local $i i32)
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (local.set $i (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))
    (if (i32.eq (struct.get $LuaTable $akind (local.get $t)) (i32.const 1))
      (then (return (call $ftag_dec (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t))) (local.get $i))))))
    (if (i32.eq (struct.get $LuaTable $akind (local.get $t)) (i32.const 2))
      (then (return (array.get $I64Arr (ref.as_non_null (struct.get $LuaTable $iarr (local.get $t))) (local.get $i)))))
    (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t))) (local.get $i)))
    (if (ref.test (ref i31) (local.get $v))
      (then (return (i64.extend_i32_s (i31.get_s (ref.cast (ref i31) (local.get $v)))))))
    (struct.get $LuaInt $v (ref.cast (ref $LuaInt) (local.get $v))))
  (func $spec_i_valid (param $tv anyref) (param $k i64) (result i32)
    (local $t (ref $LuaTable)) (local $v anyref) (local $ak i32)
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))) (then (return (i32.const 0))))
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (if (i64.ge_u (i64.sub (local.get $k) (i64.const 1)) (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t))))
      (then (return (i32.const 0))))
    (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
    (if (i32.eq (local.get $ak) (i32.const 2)) (then (return (i32.const 1))))
    (if (i32.eq (local.get $ak) (i32.const 1))
      (then (return (call $ftag_is (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t)))
                                                   (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))))))
    (if (local.get $ak) (then (return (i32.const 0))))
    (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t)))
                                   (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1)))))
    (i32.or (ref.test (ref i31) (local.get $v)) (ref.test (ref $LuaInt) (local.get $v))))
  ;; --check-proofs: is that so?
  (func $spec_f_valid (param $tv anyref) (param $k i64) (result i32)
    (local $t (ref $LuaTable)) (local $ak i32)
    (if (i32.eqz (ref.test (ref $LuaTable) (local.get $tv))) (then (return (i32.const 0))))
    (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
    (if (i64.ge_u (i64.sub (local.get $k) (i64.const 1)) (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t))))
      (then (return (i32.const 0))))
    (local.set $ak (struct.get $LuaTable $akind (local.get $t)))
    (if (i32.eq (local.get $ak) (i32.const 1))
      (then (return (i32.eqz (call $ftag_is (array.get $FArr (ref.as_non_null (struct.get $LuaTable $farr (local.get $t)))
                                                             (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1)))))))))
    (if (local.get $ak) (then (return (i32.const 0))))
    (ref.test (ref $FMark) (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t)))
                                            (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1))))))
  (func $lua_index_ik (param $tv anyref) (param $k i64) (param $line i32) (result anyref)
    (local $t (ref $LuaTable)) (local $v anyref)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.and (i64.ge_s (local.get $k) (i64.const 1))
                     (i64.le_s (local.get $k) (i64.extend_i32_s (struct.get $LuaTable $alen (local.get $t)))))
          (then
            (local.set $v (call $arr_get_val (local.get $t)
              (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1)))))
            (if (i32.eqz (ref.is_null (local.get $v))) (then (return (local.get $v))))))))
    (return_call $lua_index_ik_slow (local.get $tv) (local.get $k) (local.get $line)))
  ;; The rest of `t[k]`: a hole or a key outside the array part goes through
  ;; $IMap / $tab_get (hash part, then __index); a non-table receiver through
  ;; $lua_index (string library / error).
  (func $lua_index_ik_slow (param $tv anyref) (param $k i64) (param $line i32) (result anyref)
    (local $t (ref $LuaTable)) (local $hk i32) (local $v anyref)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (local.set $hk (struct.get $LuaTable $own (local.get $t)))
        (if (i32.eq (local.get $hk) (i32.const 2))
          (then
            (local.set $v (call $imap_get (ref.cast (ref $IMap) (struct.get $LuaTable $shape (local.get $t))) (local.get $k)))
            (if (i32.eqz (ref.is_null (local.get $v))) (then (return (local.get $v))))
            (if (ref.is_null (struct.get $LuaTable $meta (local.get $t))) (then (return (ref.null any))))
            (return (call $tab_get_miss (local.get $t) (call $make_int (local.get $k)) (i32.const 64)))))
        (if (i32.and (i32.ge_u (local.get $hk) (i32.const 3))
                     (ref.is_null (struct.get $LuaTable $meta (local.get $t))))
          (then (return (ref.null any))))
        (return (call $tab_get (local.get $t) (call $make_int (local.get $k))))))
    (call $lua_index (local.get $tv) (call $make_int (local.get $k)) (local.get $line)))

  ;; Truthiness of `t[k]` without boxing primitive values (for `if t[k] then`).
  ;; Inlines the $IMap probe loop so sparse int lookups run as a single leaf call.
  (func $lua_index_ik_truthy (param $tv anyref) (param $k i64) (param $line i32) (result i32)
    (local $t (ref $LuaTable)) (local $hk i32) (local $v anyref)
    (local $im (ref $IMap)) (local $st (ref $LuaArr)) (local $k32a (ref $IArr)) (local $k64a (ref $I64Arr))
    (local $h i32) (local $tag i32) (local $mask i32) (local $slot i32) (local $b i32) (local $k32 i32)
    (if (ref.test (ref $LuaTable) (local.get $tv))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i64.lt_u (i64.sub (local.get $k) (i64.const 1))
                      (i64.extend_i32_u (struct.get $LuaTable $alen (local.get $t))))
          (then
            (if (struct.get $LuaTable $akind (local.get $t)) (then (return (i32.const 1))))
            (local.set $v (array.get $TArr (ref.as_non_null (struct.get $LuaTable $arr (local.get $t)))
                            (i32.wrap_i64 (i64.sub (local.get $k) (i64.const 1)))))
            (if (i32.eqz (ref.is_null (local.get $v)))
              (then (return (call $lua_truthy (local.get $v)))))))
        (local.set $hk (struct.get $LuaTable $own (local.get $t)))
        (if (i32.eq (local.get $hk) (i32.const 2))
          (then
            (local.set $im (ref.cast (ref $IMap) (struct.get $LuaTable $shape (local.get $t))))
            (local.set $mask (struct.get $IMap $mmask (local.get $im)))
            (local.set $st (struct.get $IMap $state (local.get $im)))
            (block $miss
              (if (i32.eqz (struct.get $IMap $k64 (local.get $im)))
                (then
                  (local.set $k32 (i32.wrap_i64 (local.get $k)))
                  (br_if $miss (i64.ne (i64.extend_i32_s (local.get $k32)) (local.get $k)))
                  (local.set $h (i32.xor (local.get $k32) (i32.shr_s (local.get $k32) (i32.const 31))))
                  (local.set $h (i32.mul (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 16))) (i32.const 2146121005)))
                  (local.set $h (i32.mul (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 15))) (i32.const -2073254261)))
                  (local.set $h (i32.xor (local.get $h) (i32.shr_u (local.get $h) (i32.const 16))))
                  (local.set $tag (i32.or (i32.const 128) (i32.shr_u (local.get $h) (i32.const 25))))
                  (local.set $slot (i32.and (local.get $h) (local.get $mask)))
                  (local.set $k32a (ref.as_non_null (struct.get $IMap $k32 (local.get $im))))
                  (loop $pr32
                    (local.set $b (array.get_u $LuaArr (local.get $st) (local.get $slot)))
                    (br_if $miss (i32.eqz (local.get $b)))
                    (if (i32.eq (local.get $b) (local.get $tag))
                      (then (if (i32.eq (array.get $IArr (local.get $k32a) (local.get $slot)) (local.get $k32))
                        (then
                          (if (struct.get $IMap $vkind (local.get $im)) (then (return (i32.const 1))))
                          (return (call $lua_truthy (array.get $TArr (ref.as_non_null (struct.get $IMap $avals (local.get $im))) (local.get $slot))))))))
                    (local.set $slot (i32.and (i32.add (local.get $slot) (i32.const 1)) (local.get $mask)))
                    (br $pr32)))
                (else
                  (local.set $h (call $imap_hash (local.get $k)))
                  (local.set $tag (i32.or (i32.const 128) (i32.shr_u (local.get $h) (i32.const 25))))
                  (local.set $slot (i32.and (local.get $h) (local.get $mask)))
                  (local.set $k64a (ref.as_non_null (struct.get $IMap $mkeys (local.get $im))))
                  (loop $pr
                    (local.set $b (array.get_u $LuaArr (local.get $st) (local.get $slot)))
                    (br_if $miss (i32.eqz (local.get $b)))
                    (if (i32.eq (local.get $b) (local.get $tag))
                      (then (if (i64.eq (array.get $I64Arr (local.get $k64a) (local.get $slot)) (local.get $k))
                        (then
                          (if (struct.get $IMap $vkind (local.get $im)) (then (return (i32.const 1))))
                          (return (call $lua_truthy (array.get $TArr (ref.as_non_null (struct.get $IMap $avals (local.get $im))) (local.get $slot))))))))
                    (local.set $slot (i32.and (i32.add (local.get $slot) (i32.const 1)) (local.get $mask)))
                    (br $pr)))))
            (if (ref.is_null (struct.get $LuaTable $meta (local.get $t))) (then (return (i32.const 0))))))
        ;; No metatable and no integer key in the hash part ($SMap / $OMap, or
        ;; an empty $Shape, binarytrees' `{}` leaves): the array part was the
        ;; only place the key could be. Answering here keeps the miss off the
        ;; slow path, whose inlining depends on V8's per-module budget.
        (if (ref.is_null (struct.get $LuaTable $meta (local.get $t)))
          (then
            (if (i32.ge_u (local.get $hk) (i32.const 3)) (then (return (i32.const 0))))
            (if (i32.eqz (struct.get $Shape $n (struct.get $LuaTable $shape (local.get $t))))
              (then (return (i32.const 0))))))))
    (call $lua_truthy (call $lua_index_ik_slow (local.get $tv) (local.get $k) (local.get $line))))

  (func $lua_index_truthy (param $tv anyref) (param $k anyref) (param $line i32) (result i32)
    (local $t (ref $LuaTable)) (local $sk (ref $LuaString)) (local $sk2 (ref $LuaString))
    (local $sm (ref $SMap)) (local $idx (ref $IArr)) (local $ks (ref $StrCache))
    (local $h i32) (local $tl i32) (local $mask i32) (local $slot i32) (local $e i32) (local $pos i32)
    (if (i32.and (ref.test (ref $LuaTable) (local.get $tv)) (ref.test (ref $LuaString) (local.get $k)))
      (then
        (local.set $t (ref.cast (ref $LuaTable) (local.get $tv)))
        (if (i32.eq (struct.get $LuaTable $own (local.get $t)) (i32.const 3))
          (then
            (local.set $sk (ref.cast (ref $LuaString) (local.get $k)))
            (local.set $h (struct.get $LuaString $hash (local.get $sk)))
            (if (i32.eqz (local.get $h))
              (then (local.set $h (call $str_hash_compute (local.get $sk)))))
            (local.set $sm (ref.cast (ref $SMap) (struct.get $LuaTable $shape (local.get $t))))
            (local.set $tl (i32.or (i32.and (local.get $h) (i32.const 2113929216)) (i32.const -2147483648)))
            (local.set $mask (struct.get $SMap $mmask (local.get $sm)))
            (local.set $slot (i32.and (local.get $h) (local.get $mask)))
            (local.set $idx (struct.get $SMap $sidx (local.get $sm)))
            (local.set $ks (struct.get $SMap $mkeys (local.get $sm)))
            (block $miss (loop $pr
              (local.set $e (array.get $IArr (local.get $idx) (local.get $slot)))
              (br_if $miss (i32.eqz (local.get $e)))
              (if (i32.eqz (i32.and (i32.xor (local.get $e) (local.get $tl)) (i32.const -33554432)))
                (then
                  (local.set $pos (i32.sub (i32.and (local.get $e) (i32.const 33554431)) (i32.const 1)))
                  (local.set $sk2 (ref.as_non_null (array.get $StrCache (local.get $ks) (local.get $pos))))
                  (if (if (result i32) (ref.eq (local.get $sk2) (local.get $sk))
                        (then (i32.const 1))
                        (else (if (result i32) (i32.eq (struct.get $LuaString $hash (local.get $sk2)) (local.get $h))
                          (then (call $str_eq (local.get $sk2) (local.get $sk)))
                          (else (i32.const 0)))))
                    (then
                      (if (struct.get $SMap $vkind (local.get $sm)) (then (return (i32.const 1))))
                      (return (call $lua_truthy (array.get $TArr (ref.as_non_null (struct.get $SMap $avals (local.get $sm))) (local.get $pos))))))))
              (local.set $slot (i32.and (i32.add (local.get $slot) (i32.const 1)) (local.get $mask)))
              (br $pr)))
            (if (ref.is_null (struct.get $LuaTable $meta (local.get $t))) (then (return (i32.const 0))))))))
    (call $lua_truthy (call $lua_index (local.get $tv) (local.get $k) (local.get $line))))


  ;; `t[k] = v` with __newindex dispatch. Used by user-code assignments.
  ;; Table-constructor inserts go through bare \$tab_set since they target
  ;; freshly built tables with no metatable.
  ;;
  ;; Lua: if t[k] is already present, do a raw set (no metamethod). Otherwise,
  ;; if t has __newindex:
  ;;   - table form: do lua_tabset on that table (recurses, with cycle guard)
  ;;   - function form: call __newindex(t, k, v)
  ;; If __newindex is absent, do the raw set.
  (func $lua_tabset (param $v anyref) (param $k anyref) (param $val anyref)
    (local $t (ref $LuaTable)) (local $mt (ref null $LuaTable))
    (local $mm anyref) (local $depth i32) (local $cost_saved i32)
    (block $exit (loop $top
      ;; If $v isn't a table, fall through to the metamethod path on the
      ;; value's metatable (rare; objects with __index/__newindex but no
      ;; backing table). For now require a table.
      (if (i32.eqz (ref.test (ref $LuaTable) (local.get $v)))
        (then (call $throw_lit (i32.const 200) (i32.const 24))))   ;; "attempt to index a value"
      (local.set $t (ref.cast (ref $LuaTable) (local.get $v)))
      ;; No metatable -> always a raw set (the common case; skips the presence
      ;; check entirely).
      (local.set $mt (struct.get $LuaTable $meta (local.get $t)))
      (if (ref.is_null (local.get $mt))
        (then (call $tab_set (local.get $t) (local.get $k) (local.get $val))
              (br $exit)))
      ;; Metatable present: __newindex only fires for an ABSENT key. Presence
      ;; must consider the array part too (tab_get_raw), not just the hash —
      ;; otherwise an array-part key would spuriously trigger __newindex.
      (if (i32.eqz (ref.is_null (call $tab_get_raw (local.get $t) (local.get $k))))
        (then (call $tab_set (local.get $t) (local.get $k) (local.get $val))
              (br $exit)))
      (local.set $mm (call $tab_get_str (ref.as_non_null (local.get $mt))
        (ref.as_non_null (global.get $g_mkey_newindex))))
      (if (ref.is_null (local.get $mm))
        (then (call $tab_set (local.get $t) (local.get $k) (local.get $val))
              (br $exit)))
      ;; Function form: call __newindex(t, k, val) and we're done.
      (if (ref.test (ref $LuaClosure) (local.get $mm))
        (then
          (drop (call $call_mm1 (local.get $mm) (local.get $v) (local.get $k) (local.get $val) (i32.const 3)))
          (br $exit)))
      ;; Table form: continue with $v = mm. Cycle cap matches __index.
      (local.set $v (local.get $mm))
      (local.set $depth (i32.add (local.get $depth) (i32.const 1)))
      (if (i32.gt_s (local.get $depth) (i32.const 200))
        (then (throw $LuaError (call $raised (call $lit (i32.const 504) (i32.const 42))))))
      (br $top))))
