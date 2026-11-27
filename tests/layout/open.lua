-- A program that can reach globals by name isn't analyzed.
local t = {x = 1}
_G.t = t
print(t.x)
