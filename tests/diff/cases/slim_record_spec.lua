-- Stage 4.3: Slim sealed $LuaRecord layouts and unsealing soundness boundaries.

local V = {}
V.__index = V
local function v(x, y) return setmetatable({x = x, y = y}, V) end
V.__add = function(a, b) return v(a.x + b.x, a.y + b.y) end
V.__mul = function(a, s) return v(a.x * s, a.y * s) end
-- Unused __eq should not prevent sealing, nor break identity equality on V2
local V2 = {}
V2.__index = V2
local function v2(x, y) return setmetatable({x = x, y = y}, V2) end

-- 1. Sealed record: type(), type() == "table", truthiness, identity ==, rawequal, array storage
local arr = {}
for i = 1, 20 do arr[i] = v(i * 1.5, i * -0.5) end
local a, b = arr[1], arr[2]
print("sealed_type", type(a), type(a) == "table", type(a) ~= "number", a and true or false, not a)
print("sealed_eq", a == a, a == b, a ~= b, rawequal(a, a), rawequal(a, b))
local p = v(1, 2)
local q = p * 2.5
print("sealed_ops", p.x, math.type(p.x), q.x, math.type(q.x), q.y)

-- 2. Sealed record with unused __eq vs used __eq
local Eq = {}
Eq.__index = Eq
Eq.__eq = function(l, r) return l.x == r.x and l.y == r.y end
local function veq(x, y) return setmetatable({x = x, y = y}, Eq) end
local e1, e2, e3 = veq(1, 2), veq(1, 2), veq(1, 3)
print("used_eq", e1 == e2, e1 == e3, rawequal(e1, e2))

-- 3. Unsealing boundaries: pairs, tostring, getmetatable, setmetatable, rawget/rawset, table key, #t
local P = {__tostring = function(t) return string.format("P(%d,%d)", t.x, t.y) end}
P.__index = P
local function vp(x, y) return setmetatable({x = x, y = y}, P) end
local pt = vp(3, 4)
local pk = {}
for k, val in pairs(pt) do pk[#pk + 1] = k .. "=" .. val end
table.sort(pk)
print("pairs_tos", table.concat(pk, ","), tostring(pt), getmetatable(pt) == P)

-- Used as table key (needs $LuaTable.$id hashing)
local K = {}
local function vk(x) return setmetatable({x = x}, K) end
local k1, k2 = vk(10), vk(20)
local map = {}
map[k1] = "first"
map[k2] = "second"
print("tabkey", map[k1], map[k2], map[vk(10)])

-- rawget / rawset / second setmetatable / dynamic key
local R = {}
local function vr(x) return setmetatable({x = x}, R) end
local r = vr(5)
rawset(r, "extra", 99)
local R2 = {tag = "r2"}
R2.__index = R2
setmetatable(r, R2)
print("raw_remeta", rawget(r, "x"), r.extra, r.tag)

-- Bad metatable arg #2 on birth setmetatable must still raise
local function bad_mt(m) return setmetatable({x = 1}, m) end
local ok_bm = pcall(bad_mt, 123)
print("bad_mt", ok_bm, bad_mt(nil).x)

-- Sealed v2 stored and mutated
local s2 = {v2(1.0, 2.0), v2(3.0, 4.0)}
s2[1].x = s2[1].x + s2[2].y
print("v2", type(s2[1]) == "table", s2[1].x, s2[2].y)
