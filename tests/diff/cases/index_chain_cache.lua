-- A constant-key read of a key the receiver lacks caches how its __index
-- chain resolves it ($xic_get in runtime/prelude/index.wat). Every change
-- to the chain below must be seen by the same, already warm, read site.
-- The chain is obj -> {__index = A} -> A -> {__index = B} -> B, so each
-- table's shape is checked on its own (no `C.__index = C` idiom).
local function get(o) return o.k end
local function show(label, o)
  local a, b = get(o), get(o)
  print(label, a, b)
end

local B = {}
local A = setmetatable({}, {__index = B})
local MA = {__index = A}
local obj = setmetatable({}, MA)

show("absent", obj)
B.k = "b"                                -- the last table gains the key
show("b", obj)
A.k = "a"                                -- an intermediate one gains it
show("a", obj)
A.k = nil                                -- and loses it (present, nil)
show("a-nil", obj)
B.k = false                              -- a false value is a value
show("false", obj)
B.k = nil
show("b-nil", obj)
local B2 = {}
setmetatable(B, {__index = {k = "deep"}})    -- the last table gets a metatable
show("deep", obj)
setmetatable(B, {__index = function(t, key) return "fn:" .. key end})
show("function", obj)
setmetatable(B, nil)
show("plain", obj)
getmetatable(A).__index = {k = "swapped"}    -- a metatable's __index changes
show("swapped", obj)
getmetatable(A).__index = B
MA.__index = {k = "ma"}                      -- the receiver's metatable's __index
show("ma", obj)
MA.__index = A
setmetatable(obj, {__index = {k = "remeta"}})  -- the receiver's metatable
show("remeta", obj)
setmetatable(obj, MA)
show("back", obj)
local own = setmetatable({}, MA)
show("fresh", own)
own.k = "own"                                -- the receiver gains it
show("own", own)

-- the last table turns into a dictionary (many keys, then a non-string one)
for i = 1, 40 do B["f" .. i] = i end
B[1] = true
show("dict", obj)
B.k = "dict-k"
show("dict-k", obj)

-- many classes through one site, more than the cache keeps
local classes = {}
for i = 1, 7 do
  local C = {k = "c" .. i}
  classes[i] = {__index = C}
end
for round = 1, 3 do
  local line = {}
  for i = 1, 7 do line[#line + 1] = get(setmetatable({}, classes[i])) end
  print(round, table.concat(line, " "))
end
classes[3].__index.k = nil
print(get(setmetatable({}, classes[3])))

-- the cell form (a read used in arithmetic)
local Num = {n = 1}
local x = setmetatable({}, {__index = Num})
local function inc(o) return o.n + 1 end
print(inc(x), inc(x))
Num.n = 2.5
print(inc(x), inc(x))
Num.n = nil
print((pcall(inc, x)))

-- a last table that never had the key gains a metatable supplying it
local X = {}
local obj3 = setmetatable({}, {__index = X})
show("x-absent", obj3)
setmetatable(X, {__index = {k = "x-deep"}})
show("x-deep", obj3)

-- a metatable of the same shape whose first key isn't __index: a cached
-- position must be "__index" in the metatable read now
local Y = {k = "y"}
local m1 = {__index = Y}
local m2 = {foo = Y}
show("m1", setmetatable({}, m1))
show("m2", setmetatable({}, m2))

-- a receiver holding the key itself, under a metatable whose chain is cached
-- (stored after construction: a constructor's key would be a layout field,
-- read before any cache)
local Z = {k = "z"}
local mz = {__index = Z}
show("z", setmetatable({}, mz))
local mine = {a = 1}
mine.k = "mine"
show("mine", setmetatable(mine, mz))
