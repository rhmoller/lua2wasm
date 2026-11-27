-- `v == "literal"` compiles to an identity-then-bytes test ($eq_lit_str),
-- and setmetatable({...}, mt) to an inline store ($setmeta_new): both as
-- reference Lua behaves, for every kind of value.
local E = setmetatable({}, {__eq = function() print("__eq called") return true end})
local vals = {"idle", "id" .. "le", "other", 1, 1.0, true, E, print}
for i = 1, #vals + 1 do
  local v = vals[i]
  print(i, v == "idle", "idle" ~= v, v == "1", v ~= "")
end
local states = {"idle", "chase", "attack"}
local n = 0
for r = 1, 3 do
  for i = 1, #states do
    local st = states[i]
    if st == "idle" then n = n + 1 elseif st ~= "attack" then n = n + 10 end
  end
end
print(n)

local mt = {__index = function(t, k) return k .. "!" end}
local a = setmetatable({x = 1}, mt)
print(a.x, a.y, getmetatable(a) == mt)
local b = setmetatable({}, nil)
print(getmetatable(b))
print((pcall(setmetatable, {}, 5)))
print((pcall(function() return setmetatable({1, 2}, "no") end)))
local p = setmetatable({}, {__metatable = "locked"})
print(getmetatable(p), pcall(setmetatable, p, {}))
