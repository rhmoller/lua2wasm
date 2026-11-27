-- Soundness of the table-layout analysis (layout.c): assert(false, v) raises v.
local o = {x = 1}
local ok, e = pcall(function() assert(false, o) end)
e.x = 0.5
print(ok, o.x, math.type(o.x))
