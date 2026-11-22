-- Everything here is typed: the report has nothing to say but the totals.
local function fib(n)
  if n < 2 then return n end
  return fib(n - 1) + fib(n - 2)
end
local s = 0.0
for i = 1, 100 do
  s = s + i * 0.5
end
local n = 0
for i = 1, fib(10) do n = n + i % 7 end
print(s, n)
