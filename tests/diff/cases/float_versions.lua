-- Float versions of loops (design note 26, "int-or-float fields"): a loop
-- over fields that hold integers or floats runs a float copy while no
-- table holds an integer in them, and its ordinary code otherwise. Every
-- result here must be what the ordinary code computes.
local function body(x, v) return {x = x, v = v, m = 1.5} end
local bodies = {body(0, 0), body(1.5, 0.25), body(-2.0, 0.5)}  -- one holds integers

local function step(bs, dt, n)
  for k = 1, n do
    for i = 1, #bs do
      local b = bs[i]
      local x, v = b.x, b.v
      v = v - x * dt * b.m
      b.v = v
      b.x = x + v * dt
    end
  end
end

local function energy(bs)
  local e = 0
  for i = 1, #bs do
    local b = bs[i]
    e = e + 0.5 * b.m * b.v * b.v + b.x * b.x
  end
  return e
end

print(math.type(bodies[1].x), energy(bodies))
step(bodies, 0.01, 3)                 -- first call: integers present, ordinary loop
print(math.type(bodies[1].x), string.format("%.12f", energy(bodies)))
step(bodies, 0.01, 50)                -- floats everywhere now: float version
print(string.format("%.12f %.12f", bodies[1].x, energy(bodies)))
bodies[2].x = 3                       -- an integer again, from outside
print(math.type(bodies[2].x), string.format("%.12f", energy(bodies)))
step(bodies, 0.01, 5)
print(math.type(bodies[2].x), string.format("%.12f %.12f", bodies[2].x, energy(bodies)))

-- an integer-typed store abandons the version; break and return inside
local function scan(bs, limit)
  local found = 0
  for i = 1, #bs do
    local b = bs[i]
    if b.x > limit then found = i break end
    b.v = b.v * 0.5
  end
  return found
end
local function first_neg(bs)
  for i = 1, #bs do
    local b = bs[i]
    if b.v < 0 then return i, b.v end
  end
  return 0, 0.0
end
print(scan(bodies, 2.5), first_neg(bodies))

-- nested loops inside one that gets a float version
local grid = {body(0, 1), body(2, 3)}
for _ = 1, 3 do
  for i = 1, #grid do
    local g = grid[i]
    for j = 1, 4 do g.x = g.x + g.v * 0.5 + j * 0.0 end
  end
end
print(grid[1].x, grid[2].x, math.type(grid[1].x))

-- an accumulator that starts as an integer
local acc = 0
for i = 1, #bodies do acc = acc + bodies[i].m end
print(acc, math.type(acc))
