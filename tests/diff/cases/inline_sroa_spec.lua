-- Stage 4.1 + 4.2: AOT inlining, SROA, subclass ctor folding, 1-hop float func,
-- and speculated LK_NUM field reads — semantics and soundness boundaries.

local log = {}
local function trace(tag, v)
  log[#log + 1] = tag
  return v
end

local V = {}
V.__index = V
local function v(x, y) return setmetatable({x = x, y = y}, V) end
V.__add = function(a, b) return v(a.x + b.x, a.y + b.y) end
V.__sub = function(a, b) return v(a.x - b.x, a.y - b.y) end
V.__mul = function(a, b)
  if type(a) == "number" then return v(a * b.x, a * b.y) end
  return v(a.x * b, a.y * b)
end
V.__unm = function(a) return v(-a.x, -a.y) end
function V:len2() return self.x * self.x + self.y * self.y end
function V:norm()
  local l = math.sqrt(self:len2())
  if l > 0 then return v(self.x / l, self.y / l) end
  return v(0, 0)
end
function V:const_ret() return 42 end

-- 1. Left-to-right evaluation order with side effects when hoisting inlined calls
local function combine(a, b, c) return a + b * 10 + c * 100 end
local r1 = combine(
  trace("a", 1),
  (v(trace("b1", 2), trace("b2", 3)) + v(trace("b3", 4), trace("b4", 5))).x,
  trace("c", 6)
)
print("order", r1, table.concat(log, ","))

-- 2. Short-circuit and/or must never hoist side-effecting RHS
log = {}
local cond_f = false
local cond_t = true
local sc1 = cond_f and (v(trace("no1", 1), 0) + v(2, 0)).x
local sc2 = cond_t or (v(trace("no2", 1), 0) + v(2, 0)).x
local p1, p2 = v(1, 2), v(3, 4)
local sc3 = cond_t and (p1:len2() < p2:len2())
print("short", sc1, sc2, sc3, table.concat(log, ","))

-- 3. Both operand orders of __mul (type(a) == "number" vs table)
local m1 = v(2, 3) * 4
local m2 = 4 * v(2, 3)
local m3 = -v(1.5, -2.5)
print("mul", m1.x, m1.y, math.type(m1.x), m2.x, m2.y, m3.x, m3.y)

-- 4. SROA loop accumulator + definite-init if/else + exact int/float preservation
local acc = v(0, 0)
for i = 1, 5 do
  acc = acc + v(i, i * 0.5)
end
local n1 = v(3.0, 4.0):norm()
local n0 = v(0, 0):norm()
print("sroa", acc.x, math.type(acc.x), acc.y, math.type(acc.y), string.format("%.3f %.3f", n1.x, n1.y), n0.x, math.type(n0.x))

-- 5. SROA soundness boundaries: identity, __index fallback on nil, pairs, dynamic key
local t_id1 = v(1, 2)
local t_id2 = v(1, 2)
print("ident", t_id1 == t_id1, t_id1 == t_id2, rawequal(t_id1, t_id1))
local FB = {default_val = 99}
FB.__index = FB
local fb_t = setmetatable({x = 1, y = nil}, FB)
print("fallback", fb_t.x, fb_t.default_val)
local dyn_k = "x"
local dyn_t = v(7, 8)
print("dyn", dyn_t[dyn_k])
local pkeys = {}
local pt = v(10, 20)
for k, val in pairs(pt) do pkeys[#pkeys + 1] = k .. "=" .. tostring(val) end
table.sort(pkeys)
print("pairs", table.concat(pkeys, ","))

-- 6. Subclass ctor folding & __newindex / __metatable soundness
local Base = {}
Base.__index = Base
function Base.new(x)
  return setmetatable({pos = v(x, 0), vel = v(0, 0), age = 0, hp = 10}, Base)
end
function Base:step(dt)
  self.age = self.age + dt
  self.pos = self.pos + self.vel * dt
end
function Base:dist(o)
  return math.abs(self.pos.x - o.pos.x)
end

local Sub = setmetatable({}, {__index = Base})
Sub.__index = Sub
function Sub.new(x, vx)
  local s = Base.new(x)
  s.vel = v(vx, 0.5)
  s.cd = 1.5
  return setmetatable(s, Sub)
end
function Sub:step(dt, target)
  Base.step(self, dt)
  self.cd = self.cd - dt
  if self:dist(target) < 5 then
    self.vel = v(0, 0) -- dead store of int Vec after last vel read
  end
end

local tgt = Base.new(10)
tgt.vel = v(1, 0)
local subs = {Sub.new(0, 2.0), Sub.new(8, 1.0)}
for f = 1, 5 do
  tgt:step(0.5)
  for i = 1, #subs do
    subs[i]:step(0.5, tgt)
  end
end
print("sub", string.format("%.2f %.2f %.2f %.2f", subs[1].pos.x, subs[1].cd, subs[2].pos.x, subs[2].age))

-- Subclass with __newindex MUST still invoke __newindex
local ni_hits = 0
local NI = {__newindex = function(t, k, val) ni_hits = ni_hits + 1; rawset(t, k, val) end}
local function mk_ni()
  local o = setmetatable({a = 1}, NI)
  o.b = 2
  return setmetatable(o, Base)
end
local o_ni = mk_ni()
print("newindex", ni_hits, o_ni.a, o_ni.b)

-- Protected __metatable MUST still raise on second setmetatable
local Prot = {__metatable = "locked"}
local function mk_prot()
  local o = setmetatable({a = 1}, Prot)
  return setmetatable(o, Base)
end
local ok_prot, err_prot = pcall(mk_prot)
print("prot", ok_prot, tostring(err_prot):find("protected") ~= nil)

-- 7. Nil receiver on a method that ignores self MUST still raise
local maybe_v = nil
if r1 < 0 then maybe_v = v(1, 2) end
local ok_nil, err_nil = pcall(function() return maybe_v:const_ret() end)
print("nilrecv", ok_nil, tostring(err_nil):find("index") ~= nil)

-- 8. Speculated LK_NUM field reads across int->float->int transitions in a loop
local pts = {v(1, 2), v(3.5, 4.5), v(5, 6), v(7.5, 8.5)}
local sum_x, sum_y = 0, 0
for step = 1, 4 do
  for i = 1, #pts do
    local p = pts[i]
    sum_x = sum_x + p.x
    sum_y = sum_y + p.y
    if step == 2 and i == 3 then
      p.x = p.x * 0.5
    elseif step == 3 and i == 2 then
      p.x = 10 -- float -> int transition mid-loop!
    else
      p.x = p.x + 0.25
    end
  end
end
print("spec_num", sum_x, math.type(sum_x), sum_y, math.type(sum_y), pts[2].x, math.type(pts[2].x))
