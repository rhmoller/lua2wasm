-- Calls the table-layout analysis pins to one function become direct
-- (design note 26, phase 3): methods, functions in tables, globals. They
-- must behave exactly like the generic call: a nil callee raises, error
-- levels and stack overflow see their frame, tail calls stay proper, and
-- typed math through a local alias computes what the builtin does.
local Vec = {}
Vec.__index = Vec
function Vec.new(x, y) return setmetatable({x = x, y = y}, Vec) end
function Vec:dot(o) return self.x * o.x + self.y * o.y end
function Vec:scaled(k) return Vec.new(self.x * k, self.y * k) end
function Vec:len() return math.sqrt(self:dot(self)) end
local a, b = Vec.new(3.0, 4.0), Vec.new(1.5, -2.0)
print(a:dot(b), a:len(), a:scaled(2):len(), b:scaled(0.5).x)

-- a method that is nil when called: the usual error, caught
function Vec:later() return "later" end
local Other = {}
Other.__index = Other
local o = setmetatable({x = 1, y = 2}, Other)
local ok, err = pcall(function() return o:missing() end)
print(ok, err:find("attempt to call") ~= nil)

-- error levels through a direct call
local E = {}
function E.fail(msg) error(msg, 2) end
function E.caller() E.fail("boom") end
local ok2, err2 = pcall(E.caller)
print(ok2, (err2:gsub("^.-:(%d+):", "%1:")))

-- deep recursion through a method: a catchable stack overflow
local R = {}
function R:inf(k) local v = self:inf(k + 1) return v end
local ok3, err3 = pcall(R.inf, R, 1)
print(ok3, err3:find("stack overflow") ~= nil)

-- deep tail calls through methods and table functions stay in constant stack
local T = {}
function T.count(k, acc) if k == 0 then return acc end return T.count(k - 1, acc + 1) end
function T:mcount(k) if k == 0 then return "done" end return self:mcount(k - 1) end
print(T.count(500000, 0), T:mcount(500000))

-- typed math through local aliases and library fields
local sqrt, abs, floor, sin = math.sqrt, math.abs, math.floor, math.sin
local s = 0.0
for i = 1, 10 do s = s + sqrt(i) + abs(-i) + floor(i) + sin(i * 0.5) end
print(string.format("%.10f", s), abs(math.mininteger) == math.mininteger, math.type(abs(-3)), math.type(abs(-3.5)))
print(math.type(floor(7)), math.type(sqrt(4)), math.exp(0), math.log(1), math.cos(0))
