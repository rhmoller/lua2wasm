-- Soundness of the table-layout analysis (layout.c): a store right after a
-- table's constructor goes through __newindex when its metatable has one.
local function other() return "other" end
local mt = {__newindex = function(t, k, v) rawset(t, k, other) end}
local C = setmetatable({}, mt)
C.m = function() return "m" end
print(C.m())
local store = {}
local function f() return "f" end
local function g() return "g" end
local mt2 = {__newindex = store, __index = {m = g}}
local D = setmetatable({}, mt2)
D.m = f
print(D.m(), rawget(D, "m"), store.m == f)
