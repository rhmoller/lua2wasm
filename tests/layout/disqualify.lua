-- What keeps a site from getting a layout.
local a = {name = "a", n = 1}
local key = "n"
a[key] = 2                        -- a computed string key: no layout

local b = {i = 1, j = 2}
b[1] = "first"                    -- an integer key: the layout stays

local c = {v = 1, w = 2}
c.w = nil                         -- w may be absent: only v is in the layout

local function maybe() if b.i > 5 then return 1 end end
local d = {u = maybe(), k = 3}    -- u may start nil: only k

local e = {p = 1}
local mt = debug.getmetatable(e)  -- passed to a builtin with no model: escapes

local f = {q = 1}
local holder = {f}
debug.getmetatable(holder)        -- f escapes with the table that holds it

local g = {}                      -- no constant fields
g.later = 1
print(a.n, b[1], c.v, d.k, e.p, f.q, g.later, mt)
