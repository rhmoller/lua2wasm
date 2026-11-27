-- Soundness of the table-layout analysis (layout.c): os.time reads its
-- table's fields through __index.
local d = setmetatable({y = 1}, {__index = function(t, k) t.y = 0.5; return 2000 end})
print(os.time(d) ~= nil)
print(d.y, math.type(d.y))
