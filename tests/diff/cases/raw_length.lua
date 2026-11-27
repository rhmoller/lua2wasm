-- `#x` the layout analysis proves can't call __len (x always a string, or a
-- table that never gets a metatable) is the raw length as a typed integer
-- (layout.c, prove_len); one that may reach __len stays generic.
local t, s = {1, 2, 3}, "hello"
local n = 0
for i = 1, #t do n = n + #s * i end
print(n, #t + #s, math.type(#t), #t // 2, #s / 2)
t[#t + 1] = 4
t[#t + 1] = 5
print(#t, #"", #{}, #{nil, 2})
local m = setmetatable({}, {__len = function() return 2.5 end})
local both = {t, m}
for i = 1, 2 do print(#both[i], math.type(#both[i])) end
local u = {}
local function grow(x) x[#x + 1] = #x * 10 end
for i = 1, 4 do grow(u) end
print(#u, u[4])
print((pcall(function() local z = 5 return #z end)))
