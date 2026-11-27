-- A direct entry takes an int-or-float parameter as a maybe cell (tag, i64,
-- f64, boxed value) when it computes with it or stores it into an unboxed
-- table field (FuncSig.cell), and a layout constructor takes such fields
-- unboxed. Every kind of value must still arrive intact.
local V = {}
V.__index = V
local function v(x, y) return setmetatable({x = x, y = y}, V) end
V.__add = function(a, b) return v(a.x + b.x, a.y + b.y) end
V.__mul = function(a, s)
  if type(a) == "number" then return v(a * s.x, a * s.y) end
  return v(a.x * s, a.y * s)
end
V.__unm = function(a) return v(-a.x, -a.y) end
function V:scaled(k) return v(self.x * k, self.y * k) end
local function show(p) print(p.x, p.y, math.type(p.x), math.type(p.y)) end

show(v(1, 2))                       -- integers
show(v(1.5, -0.0))                  -- floats, a negative zero
show(v(2^53, 1 // 1))               -- a large float, an integer
show(v(math.maxinteger, math.mininteger))
local a, b = v(1, 2.5), v(3, 4)
show(a + b)                         -- arithmetic results as cells
show(a * 2)
show(2 * a)                         -- the number on the left
show(a * 0.5)
show(-a)
show(a:scaled(3))
show(a:scaled(1.5))
local s = "7"                       -- a string converts in the arithmetic
show(a:scaled(s))
local n = 0
for i = 1, 5 do
  local p = v(i, i / 2)
  n = n + (p * i).x + (p + a).y
end
print(n)
-- through a value the analysis can't type
local vals = {1, 2.5, "3"}
for i = 1, #vals do show(a:scaled(vals[i])) end
-- errors still come from the right place
print((pcall(function() return a:scaled({}) end)))
print((pcall(function() return a:scaled(nil) end)))
print((pcall(function() return v(1) end)))   -- a missing argument is nil
