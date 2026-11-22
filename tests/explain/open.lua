-- --explain: _G reaches builtins by name, so tree-shaking stays off and the
-- report says where.
local name = "pr" .. "int"
_G[name]("hi")
local total = 0
for i = 1, 10 do total = total + _G.math.max(i, 3) end
print(total)
