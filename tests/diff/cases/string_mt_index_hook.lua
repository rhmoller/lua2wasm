-- xfail: replacing the string metatable's __index isn't seen by method
-- calls on strings. When fixed, the layout analysis must stop pinning
-- string methods to the string library (layout.c, read_string).
local mt = getmetatable("")
local old = mt.__index
mt.__index = function(s, k) if k == "shout" then return function(x) return x:upper() .. "!" end end return old[k] end
print(("hi"):shout(), ("ab"):rep(2))
