-- A direct metamethod whose table operand may be nil (an array element read
-- past the end): a nil takes the generic operator, which raises, or calls the
-- other operand's handler (`nil + v` runs V.__add(nil, v)).
local V = {}
V.__index = V
local function v(x) return setmetatable({x = x}, V) end
V.__add = function(a, b)
  if a == nil then return v(b.x + 100) end
  return v(a.x + (type(b) == "number" and b or b.x))
end
V.__mul = function(a, s) return v(a.x * s) end
V.__unm = function(a) return v(-a.x) end
local arr = {v(1), v(2)}
local s = v(0)
local sum = 0
for i = 1, 3 do
  local p = arr[i]
  local ok1, r1 = pcall(V.__mul, p, 2)       -- the handler itself
  local q = arr[i]
  if q then
    sum = sum + (q * 2).x + (-q).x + (q + s).x + (q + 1).x + (2.5 * 2 + 0 == 5 and 1 or 0)
  end
  print(i, ok1, (pcall(function() return q * 2 end)), (pcall(function() return -q end)))
  local r = arr[i]
  local ok, w = pcall(function() local u = r; return (u * 3).x end)
  print(ok, ok and w)
end
print(sum)
local n = arr[3]
print((nil + s).x, pcall(function() return n * 2 end) == false)
local last
for i = 1, 3 do
  local p = arr[i]
  local ok = pcall(function() last = p end)
  local okm = select(1, pcall(function() return (arr[i] * 2).x end))
  print(i, ok, okm)
end
