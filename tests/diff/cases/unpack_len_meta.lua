-- xfail: table.unpack ignores __len (the runtime takes the raw length).
-- The layout analysis models the __len call already (layout.c, table_len).
local t = setmetatable({1, 2, 3}, {__len = function() return 2 end})
print(table.unpack(t))
