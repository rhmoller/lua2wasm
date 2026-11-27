-- A pinned method call or metamethod takes its callee from a global when
-- the function's closure is made at most once (outline.c,
-- compute_closure_once). Where a function expression runs more than once,
-- each object must still reach its own closure.

-- a class built in a loop: one function, a closure per iteration
local objs = {}
for i = 1, 3 do
  local C = {}
  C.__index = C
  function C:get() return i end
  C.__add = function(a, b) return a:get() * 10 + b:get() end
  objs[i] = setmetatable({}, C)
end
print(objs[1]:get(), objs[2]:get(), objs[3]:get(), objs[1] + objs[3])

-- a class built by a function called twice
local function make(n)
  local K = {}
  K.__index = K
  function K:get() return n end
  return K
end
local A, B = make("a"), make("b")
local x, y = setmetatable({}, A), setmetatable({}, B)
print(x:get(), y:get())

-- a goto loop in a function (run once) that builds a class (a goto in the
-- main chunk would keep the whole chunk from this analysis)
local function with_goto()
  local made, n = {}, 0
  ::again::
  n = n + 1
  local G = {}
  G.__index = G
  function G:get() return n * 100 end
  made[n] = setmetatable({}, G)
  if n < 2 then goto again end
  print(made[1]:get(), made[2]:get())
end
with_goto()

-- built once, called many times: the closure is the one kept
local function build()
  local V = {}
  V.__index = V
  function V.new(v) return setmetatable({v = v}, V) end
  function V:twice() return self.v * 2 end
  V.__unm = function(a) return V.new(-a.v) end
  return V
end
local V = build()
local s = 0
for i = 1, 10 do s = s + V.new(i):twice() + (-V.new(i)).v end
print(s)

-- a method found through an __index function: the lookup runs code, so it
-- isn't skipped even though it always finds the same function
local count = 0
local H = {}
function H:get() return "h" end
local o = setmetatable({}, {__index = function(t, k) count = count + 1; return H.get end})
for i = 1, 3 do o:get() end
print(o:get(), count)
