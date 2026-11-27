-- Values that reach tables through less direct paths.
local Point = {}
Point.__index = Point
Point.__add = function(a, b) return setmetatable({x = a.x + b.x}, Point) end
Point.__call = function(self, k) return self.x * k end
local function P(x) return setmetatable({x = x}, Point) end

local s = P(1) + P(2.5)           -- __add builds a Point
print(s(2))                       -- __call gets the table first

local ok, err = pcall(function() error({code = 7}) end)
print(ok, err.code)               -- the error table reaches pcall's result

local set = {}
local key = {id = 1}
set[key] = true                   -- a table as a key
for k, v in pairs(set) do print(k.id, v) end  -- and back out through pairs

local function pack(...) return table.pack(...) end
local t = pack(1, "two", 3.0)
print(t.n, t[2])

local function sum(...t) local n = 0 for i = 1, t.n do n = n + t[i] end return n end
print(sum(1, 2, 3))
