-- Specialized table.sort(t, cmp) tests: dense AK_INT, records, edge cases, errors.

-- 1. Dense AK_INT sorted by external float array (particles pattern)
local py = {}
local depth = {}
for i = 1, 50 do
  py[i] = ((i * 37) % 50) * 0.5 + 0.25
  depth[i] = i
end
table.sort(depth, function(a, b) return py[a] < py[b] end)
local ok_order = true
for i = 2, #depth do
  if py[depth[i - 1]] > py[depth[i]] then ok_order = false end
end
print("int_by_py", ok_order, depth[1], py[depth[1]], py[depth[50]])

-- 2. Dense AK_INT with named local descending comparator and ties
local nums = {5, 1, 9, 3, 5, 2, 9, 0, -4, 7, 3, 1}
local function desc(a, b) return a > b end
table.sort(nums, desc)
print("desc", table.concat(nums, ","))

-- 3. Small sizes (0, 1, 2, 3)
local e0, e1, e2, e3 = {}, {42}, {9, 4}, {3, 1, 2}
table.sort(e0, desc)
table.sort(e1, desc)
table.sort(e2, desc)
table.sort(e3, desc)
print("small", #e0, e1[1], e2[1], e2[2], e3[1], e3[2], e3[3])

-- 4. Table of records (TSORT_ANY path)
local recs = {{k = 3, s = "c"}, {k = 1, s = "a"}, {k = 4, s = "d"}, {k = 2, s = "b"}}
table.sort(recs, function(a, b) return a.k < b.k end)
print("recs", recs[1].s, recs[2].s, recs[3].s, recs[4].s)

-- 5. Invalid order function raises catchable error
local bad = {1, 2, 3, 4, 5, 6, 7, 8}
local ok1, err1 = pcall(function()
  table.sort(bad, function(a, b) return true end)
end)
print("bad_ord", ok1, type(err1))

-- 6. Comparator with side effect / mutating table mid-sort
local mut = {4, 3, 2, 1}
local calls = 0
table.sort(mut, function(a, b)
  calls = calls + 1
  if calls == 1 then mut[5] = 99 end
  return a < b
end)
print("mut", mut[1], mut[2], mut[3], mut[4], mut[5], calls > 0)

-- 7. Non-table argument raises catchable error
local ok2 = pcall(function()
  table.sort(123, function(a, b) return a < b end)
end)
print("bad_tab", ok2)
