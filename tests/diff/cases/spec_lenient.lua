-- A speculated float read that is an operand of arithmetic making a float
-- of it anyway (`/`, `^`, or a float other operand) takes an integer
-- element too, converted as Lua converts it (stmt.c, spec_lenient). Two
-- such reads together are integer arithmetic on integers: those stay
-- strict, and an integer restarts the iteration.
local function mixed(t, n)
  local s, out = 0.0, {}
  for i = 1, n do
    local v = t[i] * 0.5 + t[i] / 4 + (t[i] - 1.5) + (t[i] / 1e18) ^ 2
    s = s + v
    out[i] = v
  end
  return s, out
end
local function pairs2(t, n)
  local out = {}
  for i = 1, n - 1 do
    local d = 0.25
    d = d + (t[i] - t[i + 1])          -- strict: both are reads
    out[i] = t[i] - t[i + 1]
  end
  return out
end
local function show(label, t)
  local parts = {}
  for i = 1, #t do parts[#parts + 1] = string.format("%s:%s", tostring(t[i]), math.type(t[i])) end
  print(label, table.concat(parts, " "))
end
for round = 1, 2 do
  local a = {1, 2.5, 3, 4.25, 5}
  local s, out = mixed(a, 5)
  print(round, s)
  show("mixed", out)
  show("pairs", pairs2(a, 5))
  show("ints", pairs2({10, 3, 7, 1}, 4))
  local big = {2^53 + 1, 2^62, -2^63, 1.5}
  big[1] = math.tointeger(2^53) + 1
  local s2, out2 = mixed(big, 4)
  print(s2)
  show("big", out2)
end
