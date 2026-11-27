-- Soundness of the table-layout analysis (layout.c): math.modf of an integer
-- returns that integer.
local o = {x = math.modf(3)}
print(o.x, math.type(o.x))
local p = {x = math.modf(2.5)}
print(p.x, math.type(p.x))
