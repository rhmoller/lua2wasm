-- Constructors with the same keys share a layout; a field's type joins every
-- store (integer 0 at one site, floats elsewhere); an array of them is typed.
local bodies = {
  {x = 0, y = 0, mass = 1.5},
  {x = 1.25, y = -2.5, mass = 0.5},
}
local function step(bs, dt)
  for i = 1, #bs do
    local b = bs[i]
    b.x = b.x + dt * b.mass
    b.y = b.y - dt
  end
end
step(bodies, 0.01)
local p = {x = 1, y = 2}          -- same keys as no other site: its own layout
p.x = p.x + 1                     -- stays an integer
print(bodies[1].x, p.x)
