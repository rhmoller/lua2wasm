-- A library table used as a value can be stored into through the alias.
local m = math
print(math.floor(2.5))
m.floor = function(x) return "floored " .. x end
print(math.floor(2.5), math.max(1, 2))
