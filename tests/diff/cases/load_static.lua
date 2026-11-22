-- load() of a chunk the compiler can read is compiled: values, scope (the
-- chunk sees globals, not the caller's locals), varargs, syntax errors and
-- modes give what reference Lua gives.
local f = load("return 1 + 2")
print(f())
local x = 10
local g = load("return x")
print(g())
y = 5
print(load("return y * 2")())
local op <const> = "+"
local add = load("return function(a, b) return a " .. op .. " b end")()
print(add(3, 4))
print(load("local a, b = ... return b, a")(1, 2))
local bad, msg = load("x = ")
print(bad, type(msg))
print(load("return 1", "chunk", "t")())
print((load("return 1", "=name", "b")))
local h1, h2 = load("return {}"), load("return {}")
print(h1 ~= h2, h1() ~= h1())
print(load "return 'paren-less'"())
print(load("return load('return 42')")()())
local up = 0
local counter = load([[
  local n = 0
  return function() n = n + 1; up = (up or 0) + 1; return n end
]])()
counter(); counter()
print(counter(), up, _G.up)
print(load("goto skip; error('x'); ::skip:: return 'jumped'")())
print(pcall(load("error('inside', 0)")))
print(select("#", load("return")()), select("#", load("return ...")(1, nil, 3)))
local ok = load("local t = {} for i = 1, 3 do t[#t + 1] = i * i end return table.concat(t, ',')")
print(ok())
