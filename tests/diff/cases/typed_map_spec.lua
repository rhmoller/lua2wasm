-- Stage 5: specialized $IMap (integer-keyed) and dense $SMap (string-keyed) hash maps.
-- Covers: 32-bit/64-bit key and value widening, value-kind transitions (VK_I32,
-- VK_I64, VK_FLOAT, VK_TRUE, VK_ANY, VK_EMPTY), one-way demotion, float/int key
-- equivalence, nil/NaN errors, array-part + #t border coexistence, pairs/next
-- including mid-traversal deletion and invalid keys, metatables + ICs, and
-- runtime promotion past 32 string keys.

local function sorted_dump(t)
  local ks = {}
  for k in pairs(t) do ks[#ks + 1] = k end
  table.sort(ks, function(a, b)
    local ta, tb = type(a), type(b)
    if ta ~= tb then return ta < tb end
    return tostring(a) < tostring(b)
  end)
  local parts = {}
  for i = 1, #ks do
    local k = ks[i]
    parts[i] = tostring(k) .. "=" .. tostring(t[k])
  end
  return table.concat(parts, ",")
end

-- 1. Sparse $IMap: insert, hit, miss, overwrite, delete, re-insert, truthy, pairs
do
  local t = {}
  for i = 1, 200 do t[i * 1000] = i end
  local hits, sum = 0, 0
  for i = 1, 250 do
    if t[i * 1000] then hits = hits + 1 end
    local v = t[i * 1000]
    if v then sum = sum + v end
  end
  -- overwrite & delete half & re-insert some
  for i = 1, 200, 2 do t[i * 1000] = nil end
  for i = 2, 200, 2 do t[i * 1000] = i * 10 end
  for i = 1, 20, 2 do t[i * 1000] = -i end
  -- delete absent keys (no-op)
  t[999999] = nil
  t[-500] = nil
  local cnt, psum = 0, 0
  for k, v in pairs(t) do cnt = cnt + 1; psum = psum + k + v end
  print("imap_basic", hits, sum, cnt, psum)
end

-- 2. $IMap 32-bit -> 64-bit key widening and value widening (negative & boundary ints)
do
  local t = {}
  t[-1] = -2147483648
  t[-2147483648] = 2147483647
  t[1000000] = 42
  -- Trigger VK_I32 -> VK_I64 value widening
  t[2000000] = 1 << 40
  -- Trigger $k32 -> $mkeys key widening (preserving earlier 32-bit keys and hashes!)
  t[1 << 45] = -5
  t[math.maxinteger] = math.mininteger
  t[math.mininteger] = math.maxinteger
  -- Rehash after widening
  for i = 1, 100 do t[(1 << 40) + i * 7] = (1 << 35) + i end
  print("imap_wide", t[-1], t[-2147483648], t[1000000], t[2000000],
        t[1 << 45], t[math.maxinteger], t[math.mininteger],
        t[(1 << 40) + 70], t[999999999999])
  -- Delete wide & narrow keys, verify truthy
  t[1 << 45] = nil
  t[-1] = nil
  print("imap_wide_del", not not t[1 << 45], not not t[-1], not not t[math.mininteger])
end

-- 3. $IMap value-kind transitions: VK_FLOAT, VK_ANY (including false!), VK_EMPTY
do
  local tf = {}
  tf[100] = 1.5
  tf[200] = 2.25
  local s = 0.0
  for i = 100, 200, 100 do s = s + tf[i] end
  -- VK_FLOAT -> VK_ANY
  tf[300] = false
  tf[400] = "hi"
  print("imap_vkind", s, tf[100], tf[200], tf[300], not not tf[300], tf[400])

  -- VK_I32 -> VK_ANY with false value (truthy must return false!)
  local ti = {}
  ti[10] = 1
  ti[20] = false
  print("imap_false", not not ti[10], not not ti[20], ti[20] == false)

  -- Delete-only on empty / VK_EMPTY
  local te = {}
  te[50] = nil
  print("imap_empty", te[50], next(te))
end

-- 4. $IMap float/int key equivalence, nil/NaN error checks, and one-way key demotion
do
  local t = {}
  t[100] = 10
  t[0] = 20
  t[math.mininteger] = 30
  -- Float equivalents must hit the exact same $IMap entries without demoting
  print("imap_eq", t[100.0], t[-0.0], t[-9223372036854775808.0])
  t[100.0] = 11
  t[-0.0] = 21
  print("imap_eq2", t[100], t[0])

  -- Mismatched reads and nil writes must return nil / be no-ops without error
  print("imap_miss", t["foo"], t[0.5], t[2.0 ^ 63], t[{}])
  t["foo"] = nil
  t[0.5] = nil

  -- nil and NaN key errors
  local ok1 = pcall(function() t[nil] = 1 end)
  local ok2 = pcall(function() t[0/0] = 1 end)
  local ok3 = pcall(function() t[0/0] = nil end)
  print("imap_err", ok1, ok2, ok3)

  -- Non-nil non-integer keys demote $IMap -> generic $Shape preserving all entries
  t["str"] = 99
  t[0.5] = 0.25
  t[2.0 ^ 63] = "big"
  print("imap_demote", t[100], t[0], t[math.mininteger], t["str"], t[0.5], t[2.0 ^ 63])
end

-- 5. Array-part + $IMap coexistence: #t border bridging and $arr_append absorption
do
  local t = {}
  t[2] = 20
  t[3] = 30
  t[4] = 40
  -- {[2]=20, [3]=30, [4]=40} has two valid Lua borders (0 and 4)
  print("imap_arr0", #t == 0 or #t == 4, t[1], t[2], t[3], t[4])
  t[1] = 10
  print("imap_arr1", #t, t[1], t[2], t[3], t[4])
  t[6] = 60
  t[5] = 50
  print("imap_arr2", #t, t[5], t[6])
  -- Delete in array part + check no duplicates in pairs
  t[2] = nil
  local cnt = 0
  for _ in pairs(t) do cnt = cnt + 1 end
  print("imap_arr3", cnt, sorted_dump(t))
end

-- 6. Direct next(t, k) on $IMap: delete-mid-traversal and invalid key error
do
  local t = {}
  for i = 10, 50, 10 do t[i] = i * 2 end
  local seen, count = {}, 0
  local k, v = next(t)
  while k ~= nil do
    seen[k] = v
    count = count + 1
    -- Delete current key mid-traversal and resume from it!
    if k == 20 or k == 40 then t[k] = nil end
    k, v = next(t, k)
  end
  local ok_bad = pcall(next, t, 999)
  print("imap_next", count, sorted_dump(seen), sorted_dump(t), ok_bad)
end

-- 7. Dense $SMap (static hint via computed string keys): VK_I32, VK_I64, VK_FLOAT, VK_TRUE, VK_ANY
do
  -- VK_I32 -> VK_I64 + rehash + compaction after deletes
  local s = {}
  for i = 1, 150 do s["k" .. i] = i end
  local sum = 0
  for i = 1, 150 do sum = sum + s["k" .. i] end
  -- Delete 100 entries (triggers lazy $dead allocation + tombstones)
  for i = 1, 100 do s["k" .. i] = nil end
  -- Re-insert some deleted keys and add new ones to trigger compaction rehash
  for i = 1, 25 do s["k" .. i] = i * 100 end
  for i = 151, 300 do s["k" .. i] = i end
  -- Widen VK_I32 -> VK_I64
  s["big"] = 1 << 42
  local cnt, sum2 = 0, 0
  for _, v in pairs(s) do cnt = cnt + 1; sum2 = sum2 + v end
  print("smap_int", sum, cnt, sum2, s["k1"], s["k50"], s["k120"], s["big"])

  -- VK_TRUE (string set) + truthy + transition to VK_ANY (with false)
  local set = {}
  for i = 1, 60 do set["n" .. i] = true end
  local thits = 0
  for i = 1, 80 do if set["n" .. i] then thits = thits + 1 end end
  set["n10"] = nil
  set["n20"] = false
  print("smap_set", thits, not not set["n1"], not not set["n10"], not not set["n20"], set["n20"] == false)

  -- VK_FLOAT + unboxed dynamic store & cell load
  local sf = {}
  for i = 1, 40 do sf["f" .. i] = i + 0.5 end
  local fsum = 0.0
  for i = 1, 40 do fsum = fsum + sf["f" .. i] end
  sf["f1"] = "str"
  print("smap_float", fsum, sf["f1"], sf["f2"])
end

-- 8. Dense $SMap: direct next(t, k) with delete-mid-traversal, invalid key, demotion
do
  local s = {}
  for i = 1, 10 do s["a" .. i] = i end
  local seen, count = {}, 0
  local k, v = next(s)
  while k ~= nil do
    seen[k] = v
    count = count + 1
    if k == "a3" or k == "a7" then s[k] = nil end
    k, v = next(s, k)
  end
  local ok_bad = pcall(next, s, "never")
  print("smap_next", count, sorted_dump(seen), sorted_dump(s), ok_bad)

  -- Mismatched read/delete does not demote; non-string non-nil write demotes cleanly
  print("smap_miss", s[100], s[0.5])
  s[100] = nil
  local ok_nil = pcall(function() s[nil] = 1 end)
  local ok_nan = pcall(function() s[0/0] = 1 end)
  s[100] = "intkey"
  s[1] = "arrkey"
  print("smap_demote", ok_nil, ok_nan, s["a1"], s["a3"], s[100], s[1], #s)
end

-- 9. Metatables (__index / __newindex) & inline-cached constant keys on $IMap and $SMap
do
  local log = {}
  local sm = {}
  for i = 1, 5 do sm["f" .. i] = i end
  sm["flag"] = false
  setmetatable(sm, {
    __index = function(_, k)
      log[#log + 1] = "idx:" .. tostring(k)
      return "fallback:" .. tostring(k)
    end,
    __newindex = function(t, k, v)
      log[#log + 1] = "new:" .. tostring(k) .. "=" .. tostring(v)
      rawset(t, k, v)
    end,
  })
  -- Present false key MUST NOT trigger __index!
  local b_flag = not not sm["flag"]
  local v_f1 = sm.f1
  local v_miss = sm.missing
  -- Overwrite present key MUST NOT trigger __newindex!
  sm.f1 = 100
  sm.f2 = nil -- delete present key MUST NOT trigger __newindex!
  sm.added = 55 -- absent key MUST trigger __newindex!
  sm.f2 = 200 -- now absent, MUST trigger __newindex!
  print("smap_mt", b_flag, v_f1, v_miss, sm.f1, sm.f2, sm.added, table.concat(log, ";"))

  local im = {}
  im[100] = 10
  im[200] = false
  local im_log = {}
  setmetatable(im, {
    __index = function(_, k)
      im_log[#im_log + 1] = "idx:" .. tostring(k)
      return 999
    end,
    __newindex = function(t, k, v)
      im_log[#im_log + 1] = "new:" .. tostring(k)
      rawset(t, k, v)
    end,
  })
  print("imap_mt", not not im[200], im[100], im[300], table.concat(im_log, ";"))
  im[100] = 11
  im[400] = 40
  print("imap_mt2", im[100], im[400], table.concat(im_log, ";"))
end

-- 10. Runtime promotion past 32 string keys ($shape_share_max -> $SMap)
do
  local function make()
    local t = { a = 1 } -- has a constant field, so starts as shared $Shape, not $tab_new_smap
    return t
  end
  local t = make()
  for i = 1, 50 do t["p" .. i] = i * 3 end
  local sum = t.a
  for i = 1, 50 do sum = sum + t["p" .. i] end
  print("smap_promote", sum, t.a, t["p1"], t["p50"])
end
