-- Classes: metatables, __index chains, inheritance, method calls.
local Base = {}
Base.__index = Base
function Base.new(x) return setmetatable({x = x}, Base) end
function Base:get() return self.x end
function Base:name() return "base" end

local Derived = setmetatable({}, {__index = Base})
Derived.__index = Derived
function Derived.new(x, y)
  local o = setmetatable({x = x, y = y}, Derived)
  return o
end
function Derived:name() return "derived" end

local objs = {Base.new(1), Derived.new(2, 3.5)}
local total = 0
for i = 1, #objs do
  local o = objs[i]
  total = total + o:get()         -- Base.get for both
  print(o:name())                 -- Base.name or Derived.name
end
local dd = Derived.new(4, 5.0)
print(total, dd:name(), dd.y)     -- Derived.name only
