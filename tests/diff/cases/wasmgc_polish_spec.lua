-- WasmGC polish: non-final multival direct calls, lenient LK_NUM reads,
-- AK_MIXED float/int hoisting, read-only $TArr hoisting, nested float
-- versions with aliasing & fallback, pure leaf inlining, and i31 index_cell.

-- 1. Direct call with a non-final call argument (adjusts to 1 result)
local function two() return 10, 20 end
local function sum3(a, b, c) return a + b + c end
print("direct_nonfinal", sum3(1, two(), 3), sum3(1, math.floor(7 / 2), 3))

-- 2. Lenient LK_NUM layout field read (int, float, and > 2^53 boundary)
local nodes = {}
for i = 1, 6 do
  nodes[i] = {f = (i % 2 == 0) and (i + 0.5) or i, v = i}
end
local function min_f(arr, n)
  local best = arr[1].f
  for i = 2, n do
    if arr[i].f < best then best = arr[i].f end
  end
  return best
end
print("lenient_lnum", min_f(nodes, 6))
-- Precision boundary: (1 << 53) + 1 vs (1 << 53) must stay exact
local big = (1 << 53)
local big_nodes = {{f = big + 1, v = 1}, {f = big, v = 2}, {f = big + 2, v = 3}}
big_nodes[4] = {f = 1.5, v = 4}
local eq_cnt = 0
for i = 1, 3 do
  if big_nodes[i].f == big + 1 then eq_cnt = eq_cnt + 1 end
end
print("lenient_lnum_exact", eq_cnt, big_nodes[1].f > big, big_nodes[2].f == big)

-- 3. Pure leaf inlining + read-only dense==3 counter-hoisted array
local function leaf_a(i, j)
  local ij = i + j - 1
  return 1.0 / (ij * (ij - 1) * 0.5 + i)
end
local xvec = {}
for i = 1, 8 do xvec[i] = 1 end
xvec[2] = 1.5
local leaf_sum = 0.0
for i = 1, 8 do
  local a = 0
  for j = 1, 8 do a = a + leaf_a(i, j) * xvec[j] end
  leaf_sum = leaf_sum + a
end
print(string.format("leaf_inline %.6f", leaf_sum))

-- 4. AK_MIXED float (akind 3) + AK_MIXED int (akind 4) hoisting with
--    dynamic int/float stores, nil holes, non-i31 ints, and __newindex
local px, py, alive = {}, {}, {}
for i = 1, 10 do px[i], py[i] = 0, 0 end
for i = 1, 10 do alive[i] = i end
local obs_sum = 0
for frame = 1, 4 do
  local w = 0
  for i = 1, #alive do
    local id = alive[i]
    local nx = px[id] + 1.25 * frame
    local ny = py[id] + 2.5 * frame
    if ny > 6 then ny = 6 end
    px[id], py[id] = nx, ny
    if id ~= 5 or frame < 2 then
      w = w + 1
      alive[w] = id
    end
  end
  for i = w + 1, #alive do alive[i] = nil end
end
for i = 1, #alive do
  local id = alive[i]
  obs_sum = obs_sum + px[id] + py[id]
end
print(string.format("mixed_hoist %d %.3f %.3f %s", #alive, obs_sum, py[1], math.type(py[1])))

-- 4b. AK_MIXED int with non-i31 integer (> 2^30) and hole + __newindex
local ni_log = 0
local mint = setmetatable({1, 2, 3, 4, 5}, {
  __newindex = function(t, k, v)
    ni_log = ni_log + k
    rawset(t, k, v)
  end,
})
mint[3] = nil -- creates hole + has_nil_store -> dense == 4
local msum = 0
for i = 1, 5 do
  local v = mint[i]
  if v then
    msum = msum + v
    mint[i] = (i == 2) and (1 << 40) or (v + 10)
  else
    mint[i] = 99 -- hole -> must fire __newindex!
  end
end
print("mixed_int_edge", msum, mint[2] == (1 << 40), mint[3], ni_log)

-- 5. Unboxed table.sort comparator + $lua_index_cell i31 fast path
local order = {1, 2, 3, 4, 6, 7, 8, 9, 10}
py[1], py[2], py[3], py[4] = 9.5, 1.2, 5.0, 3.3
table.sort(order, function(a, b) return py[a] < py[b] end)
print("sort_py", order[1], order[2], order[3], order[4])

-- 6. Nested float versions + aliasing bodies + inner fallback invalidating $hal
local function advance_like(bs, n, dt)
  for i = 1, n do
    local bi = bs[i]
    local bix, biy = bi[1], bi[2]
    local bivx, bivy = bi[3], bi[4]
    for j = i + 1, n do
      local bj = bs[j]
      local dx, dy = bix - bj[1], biy - bj[2]
      local d2 = dx * dx + dy * dy + 1.0
      local mag = dt / (math.sqrt(d2) * d2)
      bivx = bivx - dx * mag
      bivy = bivy - dy * mag
      bj[3] = bj[3] + dx * mag
      bj[4] = bj[4] + dy * mag
    end
    bi[3] = bivx
    bi[4] = bivy
    bi[1] = bix + dt * bivx
    bi[2] = biy + dt * bivy
  end
end
local b1 = {0, 0, 0.1, 0.2}
local b2 = {1.5, -0.5, -0.1, 0.3}
local b3 = {-2.0, 1.0, 0.05, -0.15}
local bs = {b1, b2, b3}
for _ = 1, 5 do advance_like(bs, 3, 0.01) end
print(string.format("nested_fv %.6f %.6f %.6f", b1[1], b2[3], b3[4]))

-- 6b. Aliased outer/inner tables (bs = {b_alias, b_alias})
local ba = {1.0, 2.0, 0.5, -0.5}
local bs_alias = {ba, ba}
advance_like(bs_alias, 2, 0.01)
print(string.format("nested_fv_alias %.6f %.6f", ba[1], ba[3]))

-- 6c. Read-only $TArr (akind 5) with hole, $FMark float, and non-table fallback
local ro = { {1.0}, nil, 2.5, {4.0} }
local ro_sum = 0.0
for i = 1, 4 do
  local e = ro[i]
  if type(e) == "table" then ro_sum = ro_sum + e[1]
  elseif type(e) == "number" then ro_sum = ro_sum + e end
end
print(string.format("ro_tarr %.2f", ro_sum))
