-- Nothing stores into the stdlib: reads of math.*, string.*, table.* and the
-- top-level builtins in a hot loop give the builtins' results, and their
-- errors are still raised (the text is not compared).
local s, parts = 0, {}
for i = 1, 200 do
  s = s + math.max(i % 7, 3) + string.byte("hello", 1 + i % 5) + math.floor(i / 3)
  if i % 50 == 0 then table.insert(parts, tostring(s)) end
end
print(s, table.concat(parts, " "), type(s), select("#", 1, 2, 3))
local f = math.sqrt
print(f(16), rawequal(f, math.sqrt), rawequal(print, print))
print((pcall(math.floor, "x")), (pcall(string.rep)), (pcall(function() return math.max() end)))
