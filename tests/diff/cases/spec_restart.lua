-- Restartable float versions (stmt.c, SpecLoop): array elements read as
-- floats behind a check; a failed check runs the iteration again in the
-- generic loop. Every way the check can fail, at every point, must give
-- what reference Lua gives. (Run with --spec-fail=N too: every Nth check
-- fails regardless.)
local function rows(n, f)
  local t = {}
  for i = 1, n do t[i] = {i * 0.5, i * 0.25, 1.5 + i, i / 3} end
  if f then f(t) end
  return t
end

-- reads before the first effect, a read past it (r[3], r[4], checked at it),
-- float stores, loop-carried accumulators
local function step(rs, n)
  local sx, sy = 0.0, 0.0
  for j = 1, n do
    local r = rs[j]
    local a, b = r[1], r[2] * 2
    sx = sx + a * b
    sy = sy + r[3] - r[4]
    r[3] = r[3] + 0.5
    r[4] = r[4] * 0.5
  end
  return sx, sy
end
local function run(label, rs, n)
  local ok, x, y = pcall(step, rs, n)
  local last = rs[n] and rs[n][3]
  print(label, ok, ok and x or "err", ok and y or "", last)
end
for pass = 1, 2 do                                -- the second pass: floats live in
  run("floats", rows(6), 6)
  run("int first", rows(6, function(t) t[1][1] = 3 end), 6)
  run("int mid", rows(6, function(t) t[4][2] = 7 end), 6)
  run("int last", rows(6, function(t) t[6][4] = 2 end), 6)
  run("int late", rows(6, function(t) t[5][3] = 1 end), 6)   -- a read past the boundary
  run("short row", rows(6, function(t) t[3] = {1.5, 2.5} end), 6)
  run("hole", rows(6, function(t) t[2][1] = nil end), 6)
  run("past end", rows(4), 6)
end

-- values the analysis can't call numbers (a string, a non-table row) go to
-- tables of their own: the analysis is whole-program, so storing them into
-- rows' tables would keep every loop above from speculating
local function rows2(n)
  local t = {}
  for i = 1, n do t[i] = {i * 0.5, i * 0.25, 1.5 + i, i / 3} end
  return t
end
local function step2(rs, n)
  local s = 0.0
  for j = 1, n do
    local r = rs[j]
    s = s + r[1] * r[2]
  end
  return s
end
local odd = rows2(4)
odd[2][2] = "2.5"
print("string", pcall(step2, odd, 4))
local bad = rows2(4)
bad[3] = 4.5
print("not table", (pcall(step2, bad, 4)))

-- break and return inside, a counter loop with a step
local function find(rs, n, limit)
  local acc = 0.0
  for j = n, 1, -1 do
    local r = rs[j]
    local v = r[1] + r[2]
    if v > limit then return j, acc end
    acc = acc + v
    if acc > 100 then break end
  end
  return 0, acc
end
local rs = rows(8)
print(find(rs, 8, 3.0), find(rs, 8, 100), find(rows(8, function(t) t[7][2] = 1 end), 8, 3.0))

-- a non-float store into another table, after the boundary
local function marks(rs, n, out)
  local s = 0.0
  for j = 1, n do
    local r = rs[j]
    local v = r[1]
    s = s + v
    out[j] = j
    r[1] = v + 1.0
  end
  return s, #out
end
print(marks(rows(5), 5, {}))
print(marks(rows(5, function(t) t[3][1] = 2 end), 5, {}))

-- an integer stored into a table a speculated read can be, between the
-- check at the boundary and the read: such a loop can't speculate
local function flip(rs, n)
  local s = 0.0
  for j = 1, n do
    local r = rs[j]
    s = s + r[1]
    r[2] = 7
    s = s + r[2]
  end
  return s
end
print(flip(rows(4), 4), flip(rows(4), 4))

-- a read past the boundary after a store to the same element: it reads
-- the stored value (a read fetched at the boundary would be stale)
local function twice(rs, n)
  local s = 0.0
  for j = 1, n do
    local r = rs[j]
    s = s + r[1]
    r[1] = r[1] * 2
    s = s + r[1] + r[2]
  end
  return s
end
print(twice(rows(5), 5), twice(rows(5), 5))
