-- Soundness of the table-layout analysis (layout.c): values past the
-- seventeenth of a return, and past the eighth of pcall's and assert's
-- results, reach the caller.
local t = {x = 1}
local function f() return 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, t end
local u = select(18, f())
u.x = 0.5
print(t.x, math.type(t.x))
local o = {x = 1}
local function g() return 1, 2, 3, 4, 5, 6, 7, 8, o end
local ok, a, b, c, d, e, h, i, j, v = pcall(g)
v.x = 0.5
print(ok, o.x, math.type(o.x))
local p = {x = 1}
local _, _, _, _, _, _, _, _, _, w1 = assert(1, 2, 3, 4, 5, 6, 7, 8, 9, p)
w1.x = 0.5
print(p.x, math.type(p.x))
