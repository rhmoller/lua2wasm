-- Soundness of the table-layout analysis (layout.c): table.pack's and a named
-- vararg table's "n" is a string key.
local o = {n = 0.5}
for k, v in pairs(table.pack(1.5, 2.5)) do o[k] = v end
print(o.n, math.type(o.n))
local q = {n = 0.5}
local function f(...t)
  for k, v in pairs(t) do q[k] = v end
end
f(1.5, 2.5)
print(q.n, math.type(q.n))
