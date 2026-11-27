-- Soundness of the table-layout analysis (layout.c): print, warn, tostring and
-- string.format call __tostring on every argument, the tenth too.
local mt = {}
mt.__tostring = function(o) o.x = 0.5; return "obj" end
local t = setmetatable({x = 1}, mt)
print(1, 2, 3, 4, 5, 6, 7, 8, 9, t)
print(t.x, math.type(t.x))
local function f() return "f" end
local function g() return "g" end
local mt2 = {}
mt2.__tostring = function(o) o.m = g; return "obj" end
local u = setmetatable({m = f}, mt2)
print(1, 2, 3, 4, 5, 6, 7, 8, 9, u)
print(u.m())
local v = setmetatable({x = 1}, {__tostring = function(o) o.x = 0.5; return "obj" end})
print(string.format("%s %s %s %s %s %s %s %s %s", 1, 2, 3, 4, 5, 6, 7, 8, v))
print(v.x, math.type(v.x))
local function rest() return 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, setmetatable({x = 1}, mt) end
local w1 = select(11, rest())
print(rest())
print(w1.x, math.type(w1.x))
