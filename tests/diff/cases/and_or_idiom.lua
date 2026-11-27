-- `c and a or b` is a or b when a is never nil or false (layout.c,
-- eval_binop); when a may be, the result keeps c's falsy values too.
local o = {f = 1}
for i = 1, 4 do o.f = (i % 2 == 0) and i or i * 0.5 end
print(o.f, math.type(o.f))
local p = {g = 1}
local function pick(c) p.g = c and false or 2 end   -- a is false: always b
pick(true) print(p.g) pick(false) print(p.g)
local q = {h = 1}
local function pick2(c, v) q.h = c and v or 3 end   -- a may be nil
pick2(true, nil) print(q.h) pick2(true, 4.5) print(q.h, math.type(q.h))
local r = {k = 1}
local function pick3(c, v) r.k = (c and v) or 0.5 end
pick3(false, 7) print(r.k) pick3(true, 7) print(r.k, math.type(r.k))
local s = {m = 1}
local function pick4(c) s.m = c and true or "no" end
pick4(true) print(s.m) pick4(nil) print(s.m)
