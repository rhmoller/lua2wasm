-- Type tests narrow: `k` is a number or a table; in the arm that tests it
-- it is a number, after that arm returns it is a table. So every store into
-- the fields is a number. Without narrowing, `a.x * k` with k a table would
-- run V's __mul and store its table result.
local V = {}
V.__index = V
local function v(x, y) return setmetatable({x = x, y = y}, V) end
local function scale(a, k)
  if type(k) == "number" then return v(a.x * k, a.y * k) end
  return v(a.x * k.x, a.y * k.y)
end
V.__mul = scale
print(scale(v(1, 2), 3).x, scale(v(1, 2), v(0.5, 4)).y)
