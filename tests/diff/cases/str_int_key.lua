-- `"literal" .. <integer>` builds one string ($str_concat_si) whose hash
-- matches every other way of making the same bytes, and `t["literal" .. i]`
-- reads look up a string-keyed map without building the key
-- ($lua_index_cell_si), falling back on a miss with a metatable, on other
-- table modes, and on non-tables.

-- 1. The string itself, at the integer extremes
do
  local vals = {0, 1, -1, 9, 10, 2147483647, 2147483648, -2147483648, -2147483649,
                math.maxinteger, math.mininteger, 1234567890123}
  for _, i in ipairs(vals) do
    local s = "k" .. i
    io.write(s, " ", #s, " ", tostring(s == "k" .. tostring(i)), "; ")
  end
  print()
  print("empty_prefix", "" .. 42, #("" .. 42))
end

-- 2. Keys built one way, read another (hash consistency)
do
  local t = {}
  for i = 1, 100 do t["key" .. i] = i end
  print("literal", t.key1, t.key50, t["key100"], t["key" .. "7"], t[string.format("key%d", 9)])
  local u = {key3 = 3, key4 = 4}
  for i = 5, 50 do u[string.format("key%d", i)] = i end
  local sum = 0
  for i = 1, 60 do
    local v = u["key" .. i]
    if v then sum = sum + v end
  end
  print("format_built", sum)
end

-- 3. Reads in arithmetic on a large string map (hits, misses, negatives)
do
  local s = {}
  for i = -50, 2000 do s["id" .. i] = i * 2 end
  local sum, miss = 0, 0
  for i = -60, 2010 do
    local v = s["id" .. i]
    if v then sum = sum + v else miss = miss + 1 end
  end
  local total = 0
  for i = 1, 2000 do total = total + s["id" .. (i * 7 % 2000 + 1)] end
  print("arith", sum, miss, total)
  s["id5"] = 1.5
  print("float_val", s["id" .. 5] + 1, s["id" .. 6] + 1)
  s["id7"] = "str"
  print("any_val", s["id" .. 7], s["id" .. 8] + 0)
end

-- 4. Misses fall back to __index; hits don't consult it
do
  local calls = 0
  local t = setmetatable({}, {__index = function(_, k) calls = calls + 1 return "dflt:" .. k end})
  for i = 1, 40 do t["n" .. i] = i end
  local hit = t["n" .. 3]
  local miss = t["n" .. 99]
  print("meta", hit, miss, calls)
  local base = {}
  for i = 1, 40 do base["b" .. i] = i end
  local child = setmetatable({}, {__index = base})
  print("chain", child["b" .. 10], child["b" .. 41])
end

-- 5. Small (shape-backed) tables, tables with other keys, non-tables
do
  local small = {a1 = 1, a2 = 2}
  print("small", small["a" .. 1], small["a" .. 2], small["a" .. 3])
  local mixed = {[1] = "one", x2 = "x"}
  mixed[{}] = true
  print("mixed", mixed["x" .. 2], mixed["x" .. 3])
  local str = "abc"
  print("string", pcall(function() return str["len" .. 1] end))
  local n = nil
  print("nil_err", (pcall(function() return n["k" .. 1] end)))
  local im = {}
  for i = 1, 100 do im[i * 1000] = i end
  print("int_map", im["k" .. 1])
end

-- 6. Delete and re-insert through built keys
do
  local t = {}
  for i = 1, 200 do t["d" .. i] = i end
  for i = 1, 200, 2 do t["d" .. i] = nil end
  local n, s = 0, 0
  for i = 1, 200 do
    local v = t["d" .. i]
    if v then n = n + 1 s = s + v end
  end
  for i = 1, 20 do t["d" .. i] = -i end
  local m = 0
  for k, v in pairs(t) do m = m + v end
  print("delete", n, s, m)
end
