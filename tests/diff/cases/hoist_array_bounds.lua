-- Tests for loop-invariant backing-array and bounds hoisting (design note 27).

-- 1. Counter-hoisted float read: in-bounds, out-of-bounds, lo=0, empty loop
local a = {1.5, 2.5, 3.5, 4.5, 5.5}
local function sum_range(t, lo, hi, step)
  local s = 0.0
  for i = lo, hi, step do
    local v = t[i]
    if v then s = s + v end
  end
  return s
end
print(string.format("%.1f %.1f %.1f %.1f",
  sum_range(a, 1, 5, 1),
  sum_range(a, 1, 7, 1),
  sum_range(a, 0, 5, 1),
  sum_range(a, 5, 1, 1)))

-- 2. Counter-hoisted negative step: in-bounds, hi=0, empty loop
print(string.format("%.1f %.1f %.1f",
  sum_range(a, 5, 1, -1),
  sum_range(a, 5, 0, -1),
  sum_range(a, 1, 5, -1)))

-- 3. Counter-hoisted AK_INT copy (in-bounds and growing destination)
local p = {10, 20, 30, 40, 50}
local q = {1, 2, 3, 4, 5}
for i = 2, 5 do q[i] = p[i] end
print(q[1], q[2], q[3], q[4], q[5])
local r = {1, 2}
for i = 1, 5 do r[i] = p[i] end
print(#r, r[1], r[3], r[5])

-- 4. Per-iteration local hoisting + runtime promotion of mixed row ({0,0,0,1.5})
local rows = {
  {0, 0, 0, 1.5},
  {1.0, 2.0, 3.0, 2.5},
  {4.0, 5.0, 6.0, 3.5},
}
for step = 1, 4 do
  for j = 1, 3 do
    local bj = rows[j]
    local s = bj[1] + bj[2] + bj[3]
    bj[1] = bj[1] + 0.5
    bj[2] = bj[2] + bj[4]
    bj[3] = s * 0.25 + 1.0
  end
end
print(string.format("%.3f %.3f %.3f %.3f", rows[1][1], rows[1][2], rows[1][3], rows[2][3]))

-- 5. Dynamic-indexed AK_INT swap + OOB append invalidating hoisted length
local d = {5, 4, 3, 2, 1}
local idx = 1
repeat
  local i, j = 1, 5
  repeat
    d[i], d[j] = d[j], d[i]
    i = i + 1; j = j - 1
  until i >= j
  idx = idx + 1
until idx > 3
print(d[1], d[2], d[3], d[4], d[5])

local g = {10, 20, 30}
local k = 1
repeat
  local v = g[k]
  if k == 2 then g[4] = 40 end
  g[k] = v + 1
  k = k + 1
until k > 4
print(#g, g[1], g[2], g[3], g[4])

-- 6. Aliased table demotion inside loop (must not hoist or must stay sound)
local orig = {1.5, 2.5, 3.5, 4.5, 5.5}
local alias = orig
local acc = 0.0
for i = 1, 5 do
  local v = orig[i]
  if type(v) == "number" then acc = acc + v end
  if i == 2 then alias[4] = "not-a-number" end
end
print(string.format("%.1f %s", acc, tostring(orig[4])))
