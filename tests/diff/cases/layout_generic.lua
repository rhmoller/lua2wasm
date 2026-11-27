-- Tables whose constructor the layout analysis turns into a typed struct
-- (design note 26), reached through every generic path: pairs/next, extra
-- keys added and deleted (compaction), a switch to a private shape, inline
-- caches shared with ordinary tables of the same keys, layout tables as
-- metatables and classes, and as keys of other tables.
local function sorted(t)
  local ks = {}
  for k, v in pairs(t) do ks[#ks + 1] = tostring(k) .. "=" .. tostring(v) end
  table.sort(ks)
  return table.concat(ks, " ")
end

-- a record with every field kind: integer, float, int-or-float, string, table
local function rec(i) return {n = i, f = i * 0.5, m = i % 2 == 0 and i or i + 0.25, s = "r" .. i, t = {i}} end
local r = rec(3)
print(math.type(r.n), math.type(r.f), math.type(r.m), r.s, r.t[1])
r.m = 7; print(math.type(r.m), r.m)
r.m = 7.5; print(math.type(r.m), r.m)

-- extra constant keys beside the layout's (computed keys would cost the
-- site its layout): 40 of them push the table to a private shape, deleting
-- half and adding more compacts it, and a boolean key goes to the hash part
r.extra1, r.extra2 = "a", "b"
print((sorted(r):gsub("table: 0x%x+", "T")))
r.extra1 = nil
r.e1 = 1
r.e2 = 2
r.e3 = 3
r.e4 = 4
r.e5 = 5
r.e6 = 6
r.e7 = 7
r.e8 = 8
r.e9 = 9
r.e10 = 10
r.e11 = 11
r.e12 = 12
r.e13 = 13
r.e14 = 14
r.e15 = 15
r.e16 = 16
r.e17 = 17
r.e18 = 18
r.e19 = 19
r.e20 = 20
r.e21 = 21
r.e22 = 22
r.e23 = 23
r.e24 = 24
r.e25 = 25
r.e26 = 26
r.e27 = 27
r.e28 = 28
r.e29 = 29
r.e30 = 30
r.e31 = 31
r.e32 = 32
r.e33 = 33
r.e34 = 34
r.e35 = 35
r.e36 = 36
r.e37 = 37
r.e38 = 38
r.e39 = 39
r.e40 = 40
r.e1 = nil
r.e3 = nil
r.e5 = nil
r.e7 = nil
r.e9 = nil
r.e11 = nil
r.e13 = nil
r.e15 = nil
r.e17 = nil
r.e19 = nil
r.e21 = nil
r.e23 = nil
r.e25 = nil
r.e27 = nil
r.e29 = nil
r.e31 = nil
r.e33 = nil
r.e35 = nil
r.e37 = nil
r.e39 = nil
r.e41 = 41
r[1], r[2.0], r[true] = "one", "two", "yes"
local cnt = 0
for _ in pairs(r) do cnt = cnt + 1 end
print(cnt, r.n, r.f, r.s, r.e2, r.e3, r[1], r[2], r[true])
r.n = r.n + 100; r.f = r.f * 2
print(r.n, r.f, r.m, r.t[1])

-- a traversal that updates layout fields and clears extra ones as it goes
local q = {a = 1, b = 2.5, c = "x"}
q.d, q.e = 4, 5
for k, v in pairs(q) do
  if k == "a" then q.a = v + 10
  elseif k == "d" then q.d = nil
  elseif k == "e" then q.e = nil
  elseif k == "b" then q.b = v * 2 end
end
print(sorted(q))

-- the same keys in an ordinary table share inline caches with the layout ones
local function getx(o) return o.x end
local function setx(o, v) o.x = v end
local ordinary = {}
ordinary.x = 1; ordinary.y = 2           -- built incrementally: not a layout site
local laid = {x = 10, y = 20}
for i = 1, 3 do
  setx(ordinary, getx(ordinary) + i); setx(laid, getx(laid) + i)
end
print(getx(ordinary), getx(laid), ordinary.y, laid.y)

-- a layout table as a class and as a metatable
local Class = {greet = function(self) return "hi " .. self.name end, kind = "class"}
Class.__index = Class
local obj = setmetatable({name = "obj", age = 3}, Class)
print(obj:greet(), obj.kind, obj.age, rawget(obj, "kind"))
local mt = {__index = function(t, k) return k .. "?" end, __tostring = function() return "M" end}
local o2 = setmetatable({z = 1}, mt)
print(o2.z, o2.missing, tostring(o2))

-- as keys, compared, counted
local set = {}
local k1, k2 = {id = 1}, {id = 2}
set[k1] = "first"; set[k2] = "second"
print(set[k1], set[k2], k1 == k2, k1.id + k2.id, #k1)

-- mixed constructors: layout fields beside a nil entry, a key that may be
-- nil later, and positional values (stored the ordinary way after the
-- struct is built)
local function mixed(i, opt)
  return {id = i, tag = "m", gone = nil, maybe = opt, 10 * i, 20 * i, w = i * 1.5}
end
local m1, m2 = mixed(1, "yes"), mixed(2, nil)
m1.maybe = nil
print(m1.id, m1.w, m1[1], m1[2], #m1, m1.gone, m1.maybe, m2.maybe, sorted(m2))
m2.maybe = "set"; m2[3] = 60
print(#m2, m2.maybe, sorted(m2))

-- a read the compiler types (the receiver is a layout table or nil): nil
-- raises the ordinary, catchable error
local function pt(x) return {px = x * 1.0, py = 2.0} end
local function dist(p) return p.px * p.px + p.py * p.py end
local pts = {pt(1), pt(2)}
print(dist(pts[1]), dist(pts[2]), (pcall(dist, pts[3])))
