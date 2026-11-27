-- Fields of layout tables (design note 26): a float field is read typed;
-- one given both an integer and floats is checked, and --explain names the
-- store to change: the integer that reaches `v` through mk's parameter.
-- (`x` holds the integer 0 too, but the loop over bodies gets a float
-- version, which reads it as a float once no table holds an integer there.)
local bodies = {
  {x = 0, m = 1.5},
  {x = 2.5, m = 0.5},
}
local function mk(v) return {v = v, w = 1.0} end
local s = 0.0
for _ = 1, 100 do
  for i = 1, #bodies do
    local b = bodies[i]
    b.x = b.x + b.m * 0.5
  end
end
local p = mk(1)
local q = mk(2.5)
for _ = 1, 100 do s = s + p.v * q.w + q.v + bodies[1].m end
print(s, bodies[1].x)
