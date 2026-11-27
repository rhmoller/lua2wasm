-- Soundness of the table-layout analysis (layout.c): table.insert(t, pos, f())
-- inserts f's result, not the position; and the table library's implicit
-- length runs __len.
local o = {x = 1}
local function id(v) return v end
local t = {}
table.insert(t, 1, id(o))
local e = t[1]
e.x = 0.5
print(o.x, math.type(o.x))
local mt = {__len = function(self) self.x = 0.5; return 0 end}
local l = setmetatable({x = 2}, mt)
table.insert(l, "a")
print(l.x, math.type(l.x))
