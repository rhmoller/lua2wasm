-- `C.__add = C.add` continues a class's initialization phase (layout.c,
-- phase_read), so the handler is known; `a:f():g()` calls each method
-- directly (a method call's receiver is one value). Both as Lua does.
local Vec = {}
Vec.__index = Vec
function Vec.new(x, y) return setmetatable({x = x, y = y}, Vec) end
function Vec:add(o) return Vec.new(self.x + o.x, self.y + o.y) end
function Vec:scale(k) self.x = self.x * k; self.y = self.y * k; return self end
function Vec:none() end
Vec.__add = Vec.add
Vec.plus = Vec.add
Vec.missing = Vec.nothing          -- not stored yet: nil, and the phase ends
local a, b = Vec.new(1, 2), Vec.new(0.5, 4)
local c = a + b
print(c.x, c.y, a:plus(b).x, Vec.missing)
local d = Vec.new(1, 1):scale(2):scale(1.5):add(a)
print(d.x, d.y)
print(pcall(function() return Vec.new(1, 1):none():scale(2) end) == false)

-- a table born with a metatable: its stores may go to __newindex, so a
-- read of an earlier key isn't a raw read
local log = {}
local C = setmetatable({}, {__newindex = function(t, k, v) log[#log + 1] = k; rawset(t, k, "via") end})
C.m = function() return "m" end
C.n = C.m
print(C.m, C.n, #log)

-- a subclass reading through its __index
local Base = {}
Base.__index = Base
function Base:hello() return "base" end
local Sub = setmetatable({}, {__index = Base})
Sub.__index = Sub
Sub.greet = Sub.hello
local s = setmetatable({}, Sub)
print(s:greet(), s:hello())
