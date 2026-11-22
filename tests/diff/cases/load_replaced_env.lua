-- load replaced through _G by a computed name: the calls keep the runtime load.
local name = "lo" .. "ad"
_G[name] = function(s) return function() return #s end end
print(load("return 1")())
