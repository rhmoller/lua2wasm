-- A program that replaces load keeps calling its own function: the chunks of
-- its load() calls are not compiled in its place.
local real = load
load = function(s) return function() return "mine: " .. s end end
print(load("return 1")())
print(type(real))
