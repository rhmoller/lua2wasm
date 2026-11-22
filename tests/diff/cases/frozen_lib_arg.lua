-- A library table passed to a function escapes; rawset through it is seen.
local function patch(t, k, v) rawset(t, k, v) end
print(table.concat({1, 2, 3}, "-"))
patch(table, "concat", function() return "patched" end)
print(table.concat({1, 2, 3}, "-"))
print(math.abs(-3), string.len("four"))
