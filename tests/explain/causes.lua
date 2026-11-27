-- --explain: one site of most causes the report names (see causes.txt).
local s = 0
for i = 1, 1000 do
  s = s + i * 0.5
end
local x = 1
local function bump() x = x + 1 end
for i = 1, 10 do bump(); s = s + x end
local t = {}
for i = 1, 10 do t[i] = i end
local acc = 0
for k, v in ipairs(t) do acc = acc + v * k end
local function add(a, b) return a + b end
local f = add
if #t > 5 then f = function(p, q) return p - q end end -- two candidates: f stays unknown; #t is raw
for i = 1, 10 do acc = add(acc, i, 1) + f(i, i) end
for x = 0, 1, 0.25 do s = s + x end
local a, b = 1, 2
local q, r = math.modf(3.5)
for i = 1, 3 do s = s + q + a end
local m = setmetatable({}, {__len = function() return 2 end}) -- `#m` may call __len
if #m > 1 then s = s + 1 end
print(s, acc, x)
