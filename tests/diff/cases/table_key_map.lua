-- Table-keyed hash maps ($OMap, $LuaTable.$own = 4): tables as keys compared
-- by identity. Covers: value-kind transitions (empty -> i32 -> i64 -> float ->
-- any), hits, misses, overwrite, delete, re-insert, growth and tombstone
-- rehash, pairs/next (with mid-traversal deletion), demotion when a string,
-- integer, float or function key arrives, the array part beside the map,
-- raw access, and __index / __newindex on a map.

local function count(t)
  local n, s = 0, 0
  for k, v in pairs(t) do
    n = n + 1
    if type(v) == "number" then s = s + v end
  end
  return n, s
end

-- 1. Insert, hit, miss, overwrite, delete, re-insert
do
  local objs, idx = {}, {}
  for i = 1, 500 do local o = {i} objs[i] = o idx[o] = i end
  local sum = 0
  for i = 1, 500 do sum = sum + idx[objs[i]] end
  print("basic", sum, idx[{}], idx[objs[1]], idx[objs[500]])
  for i = 1, 500, 2 do idx[objs[i]] = nil end
  print("deleted", count(idx))
  for i = 1, 100, 2 do idx[objs[i]] = -i end
  for i = 2, 100, 2 do idx[objs[i]] = idx[objs[i]] * 10 end
  print("reinserted", count(idx))
  idx[{}] = nil        -- delete an absent key: no-op
  print("noop", count(idx))
end

-- 2. Value kinds: i32 -> i64 -> float -> any, each read back
do
  local a, b, c, d = {}, {}, {}, {}
  local m = {}
  m[a] = 1
  m[b] = 2147483647
  print("i32", m[a], m[b])
  m[c] = 2147483648
  print("i64", m[a], m[b], m[c], math.type(m[c]))
  m[d] = -9223372036854775807 - 1
  print("min", m[d], math.type(m[d]))
  m[a] = 1.5
  print("float", m[a], m[b], m[c], math.type(m[a]), math.type(m[b]))
  m[b] = "str"
  m[c] = true
  m[d] = a
  print("any", m[a], m[b], m[c], m[d] == a, count(m))
end

-- 3. Float-first and any-first maps
do
  local k1, k2 = {}, {}
  local f = {}
  f[k1] = 0.25
  f[k2] = 3
  print("ffirst", f[k1], f[k2], math.type(f[k2]))
  local s = {}
  s[k1] = "x"
  s[k2] = 7
  s[k2] = s[k2] + 1
  print("afirst", s[k1], s[k2])
end

-- 4. Counters: m[k] = m[k] + 1, float accumulation
do
  local keys, m, fm = {}, {}, {}
  for i = 1, 10 do keys[i] = {} m[keys[i]] = 0 fm[keys[i]] = 0.5 end
  for r = 1, 50 do
    for i = 1, 10 do
      local k = keys[(r * i) % 10 + 1]
      m[k] = m[k] + 1
      fm[k] = fm[k] + 0.25
    end
  end
  local n, s = count(m)
  local fn, fs = count(fm)
  print("counters", n, s, fn, fs)
end

-- 5. Growth and tombstone-driven rehash
do
  local m, ks = {}, {}
  for i = 1, 5000 do ks[i] = {} m[ks[i]] = i end
  for i = 1, 5000 do if i % 3 ~= 0 then m[ks[i]] = nil end end
  for round = 1, 5 do
    for i = 1, 5000, 7 do m[ks[i]] = round end
    for i = 1, 5000, 7 do m[ks[i]] = nil end
  end
  local ok = true
  for i = 1, 5000 do
    local v = m[ks[i]]
    if i % 3 == 0 and i % 7 ~= 1 then ok = ok and v == i
    elseif i % 7 == 1 then ok = ok and v == nil
    else ok = ok and v == nil end
  end
  print("rehash", ok, count(m))
end

-- 6. pairs / next, deleting while traversing
do
  local m, ks = {}, {}
  for i = 1, 64 do ks[i] = {i} m[ks[i]] = i end
  local seen, sum = 0, 0
  for k, v in pairs(m) do
    seen = seen + 1
    sum = sum + v + k[1]
    m[k] = nil
  end
  print("traverse_delete", seen, sum, next(m))
  m[ks[1]] = 1
  local k, v = next(m)
  print("next_one", k == ks[1], v, next(m, k))
  print("bad_next", (pcall(next, m, {})))
  -- next() resumes from a key deleted mid-traversal
  local m2 = {}
  for i = 1, 10 do m2[ks[i]] = i end
  local n = 0
  local key = next(m2)
  while key do
    local nk = next(m2, key)
    m2[key] = nil
    n = n + 1
    key = nk
  end
  print("manual_next", n, next(m2))
end

-- 7. Demotion: other key types join a table-keyed map
do
  local k1, k2, k3 = {}, {}, {}
  local m = {}
  m[k1] = 10 m[k2] = 20
  m.name = "n"
  print("demote_str", m[k1], m[k2], m.name, count(m))
  local m2 = {}
  m2[k1] = 1.5 m2[k2] = 2
  m2[7] = "seven"
  m2[3.5] = "f"
  print("demote_num", m2[k1], m2[k2], m2[7], m2[3.5], count(m2))
  local m3 = {}
  m3[k1] = 1
  local fn = function() end
  m3[fn] = 2
  m3[k3] = 3
  print("demote_fn", m3[k1], m3[fn], m3[k3], count(m3))
  local m4 = {}
  m4[k1] = 1 m4[k2] = 2 m4[k1] = nil
  m4[true] = "t"
  print("demote_after_delete", m4[k1], m4[k2], m4[true], count(m4))
end

-- 8. Array part beside the map, raw access, #
do
  local m = {}
  local k = {}
  m[k] = "obj"
  for i = 1, 5 do m[i] = i * i end
  table.insert(m, 36)
  print("array", #m, m[6], m[k], rawlen(m), rawget(m, k))
  rawset(m, k, "raw")
  local k2 = {}
  rawset(m, k2, 99)
  print("raw", m[k], m[k2], rawget(m, {}))
  local t = {10, 20, 30}
  t[{}] = 1
  t[4] = 40
  print("arr_then_map", #t, t[4])
end

-- 9. Metatables on a table-keyed map
do
  local k1, k2 = {}, {}
  local log = {}
  local m = setmetatable({}, {
    __index = function(_, key) return key == k2 and "fallback" or nil end,
    __newindex = function(t, key, v) log[#log + 1] = v rawset(t, key, v) end,
  })
  m[k1] = 1          -- absent: __newindex
  m[k1] = 2          -- present: raw
  print("meta", m[k1], m[k2], m[{}], #log, log[1])
  local base = {}
  base[k2] = "inherited"
  local child = setmetatable({}, {__index = base})
  child[k1] = "own"
  print("chain", child[k1], child[k2], child[{}])
  -- a map that later gets a metatable
  local late = {}
  late[k1] = 5
  setmetatable(late, {__index = function() return "late" end})
  print("late", late[k1], late[k2])
end

-- 10. Tables of every kind as keys, the map as its own key
do
  local m = {}
  local rec = {x = 1, y = 2}
  local arr = {1, 2, 3}
  m[rec] = "rec"
  m[arr] = "arr"
  m[m] = "self"
  m[setmetatable({}, {__eq = function() return true end})] = "eq"
  print("kinds", m[rec], m[arr], m[m], m[{x = 1, y = 2}], count(m))
end
