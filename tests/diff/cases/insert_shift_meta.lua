-- xfail: table.insert / table.remove shift elements with raw reads and
-- writes; Lua goes through __index / __newindex. When fixed, the layout
-- analysis must model those calls too (layout.c, the table library).
local log = {}
local t = setmetatable({}, {__index = function(_, k) return "i" .. k end,
                            __newindex = function(t, k, v) log[#log + 1] = k; rawset(t, k, v) end})
rawset(t, 1, "a"); rawset(t, 2, "b")
table.insert(t, 1, "x")
print(t[1], t[2], t[3], #log)
print(table.remove(t, 1), t[1], t[2])
