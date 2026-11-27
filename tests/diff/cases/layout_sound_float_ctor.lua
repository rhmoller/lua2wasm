-- Soundness of the table-layout analysis (layout.c): a constructor inside a
-- float version of a loop may store integers into a counted field.
local a = {x = 1.5}
local function run(n)
  local s = 0.0
  for i = 1, n do
    local c = {x = i}
    s = s + c.x + a.x
  end
  return s
end
print(run(3))
print(run(3))
