-- Function-level $lnum == 0 fast path soundness test:
-- transitions mixed ($lnum > 0) -> all-float ($lnum == 0) -> mixed again ($lnum > 0).
local Vec = {}
Vec.__index = Vec
function Vec.new(x, y) return setmetatable({x = x, y = y}, Vec) end
function Vec:add(o) return Vec.new(self.x + o.x, self.y + o.y) end
function Vec:scale(k) self.x = self.x * k; self.y = self.y * k; return self end
function Vec:len2() return self.x * self.x + self.y * self.y end

-- Start with integer fields ($lnum > 0)
local a = Vec.new(3, 4)
local b = Vec.new(1, 2)
local c = a:add(b)
print(math.type(c.x), math.type(c.y), c.x, c.y, a:len2(), math.type(a:len2()))

-- Transition every live Vec to floats ($lnum == 0)
a:scale(1.5)
b:scale(0.5)
c:scale(2.0)
local d = a:add(b)
print(string.format("%.2f %.2f %.2f", d.x, d.y, d:len2()), math.type(d.x), math.type(d:len2()))

-- Scale by integer while $lnum == 0 (float * int -> float)
d:scale(-2)
print(string.format("%.2f %.2f", d.x, d.y), math.type(d.x))

-- Allocate a fresh integer Vec ($lnum > 0 again!): must NOT assume float!
local e = Vec.new(10, 20)
local f = Vec.new(5, 6)
local g = e:add(f)
print(math.type(g.x), math.type(g.y), g.x, g.y, e:len2(), math.type(e:len2()))
e:scale(2)
print(math.type(e.x), math.type(e.y), e.x, e.y)
