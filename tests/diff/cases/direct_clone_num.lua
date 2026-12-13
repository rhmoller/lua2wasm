-- Numeric direct-entry cloning: mixed int/float calls, return-type narrowing,
-- method + metamethod clones, tail calls, and fallback to base entry.

-- 1. frand-style helper: every numeric combination returns float
local seed = 123
local function rnd()
    seed = (seed * 1103515245 + 12345) % 2147483648
    return seed
end
local function frand(lo, hi)
    return lo + (rnd() % 1000) / 1000 * (hi - lo)
end
local a = frand(0, 6.25)
local b = frand(10, 20)
local c = frand(0.5, 2.5)
print(string.format("%.3f %.3f %.3f %s %s %s", a, b, c, math.type(a), math.type(b), math.type(c)))

-- 2. Return type depends on parameter types: int+int -> int, float+int -> float
local function mix_add(x, y)
    return x + y
end
local r1 = mix_add(3, 4)
local r2 = mix_add(3, 4.5)
local r3 = mix_add(3.5, 4)
local r4 = mix_add(1.25, 2.75)
print(r1, math.type(r1), r2, math.type(r2), r3, math.type(r3), r4, math.type(r4))

-- 3. Tail call to cloned function
local function tail_mix(x, y)
    return mix_add(x, y)
end
local t1 = tail_mix(10, 20)
local t2 = tail_mix(10, 0.5)
print(t1, math.type(t1), t2, math.type(t2))

-- 4. Method and metamethod with mixed scalar argument
local Vec = {}
Vec.__index = Vec
function Vec.new(x, y)
    return setmetatable({ x = x, y = y }, Vec)
end
function Vec:scale(k)
    return Vec.new(self.x * k, self.y * k)
end
function Vec.__mul(v, s)
    return Vec.new(v.x * s, v.y * s)
end

local v = Vec.new(1.5, 2.5)
local v1 = v:scale(2)
local v2 = v:scale(0.5)
local v3 = v * 3
local v4 = v * 0.25
print(string.format("%.2f %.2f | %.2f %.2f | %.2f %.2f | %.2f %.2f", v1.x, v1.y, v2.x, v2.y, v3.x, v3.y, v4.x, v4.y))

-- 5. Dynamic/non-numeric fallback still works (coercion / metamethod)
local dyn = "7"
local r5 = mix_add(dyn, 1)
print(r5, math.type(r5))
local mt = { __add = function(u, w) return u.val + w end }
local obj = setmetatable({ val = 100 }, mt)
print(mix_add(obj, 5))

-- 6. Function exceeding CLONE_MAX (5 distinct numeric combos -> 5th uses base entry)
local function combo(x, y)
    return x * 2 + y
end
local s1 = combo(1, 2)
local s2 = combo(1, 2.5)
local s3 = combo(1.5, 2)
local s4 = combo(1.5, 2.5)
local s5 = combo("3", 4)
print(s1, math.type(s1), s2, s3, s4, s5, math.type(s5))
