-- --explain --counts: what ran most comes first, whether or not it sits in a
-- loop. Static ranking puts the loop below (which runs three times) ahead of
-- scale's body, which no loop contains but which runs 20000 times.
local Vec = {}
Vec.__index = Vec

function Vec.new(x, y) return setmetatable({x = x, y = y}, Vec) end

function Vec.scale(self, k)
    return Vec.new(self.x * k, self.y * k)
end

local function drive(v, n)
    local acc = 0.0
    for i = 1, n do
        local w = v:scale(1.5)
        acc = acc + w.x
    end
    return acc
end

local t = {1, 2.5, 3}
local s = 0
for _, x in ipairs(t) do s = s + x end

print(drive(Vec.new(1.0, 2.0), 20000), s)
