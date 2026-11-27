-- `type(x) == "name"` compiles to a direct type test (expr.c, emit_type_test),
-- and the layout analysis narrows x under such tests (layout.c,
-- narrow_test): both must agree with reference Lua.
local vals = {nil, true, 1, 2.5, "s", {}, print, function() end}
for i = 1, 8 do
  local v = vals[i]
  print(i, type(v) == "nil", type(v) ~= "number", "table" == type(v), type(v) == "function",
        type(v) == "thread", type(v) ~= "userdata", (type(v) == "string") and "S" or "-")
end
local calls = 0
local function f() calls = calls + 1 return 1 end
print(type(f()) == "thread", calls)

-- narrowing: inside the arm a is a number, after the returning arm it
-- isn't; a local assigned later isn't narrowed at all
local V = {}
V.__index = V
local function v(x, y) return setmetatable({x = x, y = y}, V) end
V.__mul = function(a, s)
  if type(a) == "number" then return v(a * s.x, a * s.y) end
  return v(a.x * s, a.y * s)
end
local p = v(1, 2) * 3
local q = 0.5 * v(4, 6)
print(p.x, p.y, q.x, q.y, math.type(p.x), math.type(q.x))
local function g(t)
  local u = t
  if type(u) == "table" then u = #u end   -- reassigned: not narrowed
  return u
end
print(g({1, 2, 3}), g(7))
