-- math.floor / math.ceil of an integer over a constant: always an integer
-- (|n / k| <= 2^62 for |k| >= 2), at the extremes and in fields and loops.
local vals = {7, -7, 0, 1, -1, math.maxinteger, math.mininteger, 123456789012345}
for _, n in ipairs(vals) do
  local a, b, c, d = math.floor(n / 2), math.ceil(n / 2), math.floor(n / -3), math.ceil(n / 2.5)
  print(n, a, b, c, d, math.type(a), math.type(b), math.type(c), math.type(d))
end
-- a float numerator is not covered: huge, infinite and NaN quotients stay floats
for _, x in ipairs({7.5, 1e300, -1e300, 1 / 0}) do
  local f = math.floor(x / 2)
  print(f, math.type(f))
end
local nan = math.floor((0 / 0) / 2)
print(nan ~= nan)
-- a table numerator with __div decides the result itself
local V = setmetatable({}, {__div = function(_, k) return 10.5 / k end})
local tv = math.floor(V / 2)
print(tv, math.type(tv))
-- heap-style parent indices kept in records
local recs = {}
for i = 1, 20 do recs[i] = {p = math.floor(i / 2), q = math.ceil(i / 4)} end
local s = 0
for i = 1, #recs do s = s + recs[i].p * 3 + recs[i].q end
print(s, math.type(recs[5].p), math.type(recs[5].q))
