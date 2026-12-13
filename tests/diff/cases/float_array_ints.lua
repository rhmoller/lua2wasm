-- Integers living in dense float array parts (design note 31): they keep
-- their subtype through every reader, at the range edges and past them.
local function kinds(t)
  local out = {}
  for i = 1, #t do out[#out + 1] = math.type(t[i]) == "integer" and "i" or "f" end
  return table.concat(out)
end

-- 1. ints written into a float part, floats into an int part
local a = {}
for i = 1, 6 do a[i] = i + 0.5 end
a[2] = 7; a[4] = -3
print("1a", kinds(a), a[2], a[4], a[1])
local b = {}
for i = 1, 6 do b[i] = i end
b[3] = 2.25
print("1b", kinds(b), b[1], b[3], b[6])
b[#b + 1] = 9
b[#b + 1] = 9.5
print("1c", kinds(b), #b, b[7], b[8])

-- 2. range edges of the encoding and past them
local e = {0.5, 0.5, 0.5, 0.5, 0.5, 0.5}
e[1] = (1 << 49) - 1
e[2] = -(1 << 49)
e[3] = 1 << 49
e[4] = math.maxinteger
e[5] = math.mininteger
e[6] = -1
print("2", kinds(e))
for i = 1, #e do print("2." .. i, e[i], e[i] + 0.0, e[i] // 1) end

-- 3. generic readers on a part holding both kinds
local m = {1.5, 2, 3.5, 4}
m[2] = 2; m[4] = 4
for k, v in pairs(m) do print("3p", k, math.type(v), v) end
for k, v in ipairs(m) do print("3i", k, math.type(v), v) end
print("3n", next(m))
print("3c", table.concat(m, ","))
print("3u", table.unpack(m))
table.insert(m, 2, 10)
table.insert(m, 11.5)
print("3ins", kinds(m), table.concat(m, ","))
print("3rem", table.remove(m, 1), table.remove(m), kinds(m))
local mv = table.move(m, 1, #m, 2, {0.25})
print("3mv", kinds(mv), table.concat(mv, ","))
table.sort(m)
print("3s", kinds(m), table.concat(m, ","))
table.sort(m, function(x, y) return x > y end)
print("3sc", kinds(m), table.concat(m, ","))

-- 4. holes, nils and demotion
local h = {1.5, 2, 3.5}
h[2] = 2
h[3] = nil
print("4a", #h, kinds(h))
h[2] = nil
print("4b", #h, h[1])
local d = {1.5, 2, 3.5}
d[2] = "two"
print("4c", d[1], d[2], d[3], math.type(d[1]))
d[2] = 2
print("4d", kinds(d))

-- 5. loops over tagged slots (hoisted reads and stores)
local n = 2000
local xs, ys = {}, {}
for i = 1, n do xs[i] = 0; ys[i] = 0 end
for i = 1, n, 3 do xs[i] = i * 0.5 end
local function step(dt)
  for i = 1, n do
    local x = xs[i] + dt
    local y = ys[i] * 2.0
    if x > 100 then x = 100 end
    xs[i], ys[i] = x, y
  end
end
for _ = 1, 3 do step(1) end
local ints, floats, sx = 0, 0, 0
for i = 1, n do
  if math.type(xs[i]) == "integer" then ints = ints + 1 else floats = floats + 1 end
  sx = sx + xs[i]
end
print("5", ints, floats, sx, math.type(ys[1]), ys[1])

-- 6. an accumulator over a tagged array, past 2^53
local big = {}
for i = 1, 8 do big[i] = 0.5 end
for i = 1, 8 do big[i] = (1 << 49) - 1 end
local acc = 0
for _ = 1, 40 do
  for i = 1, #big do acc = acc + big[i] end
end
print("6", acc, math.type(acc))
local facc = 0
for i = 1, #big do facc = facc + big[i] * 1.0 end
print("6f", facc, math.type(facc))

-- 7. a sum like spectralnorm's: int-born vector, float updates
local u, v = {}, {}
for i = 1, 50 do u[i] = 1 end
for _ = 1, 3 do
  for i = 1, 50 do
    local s = 0
    for j = 1, 50 do s = s + u[j] / (i + j) end
    v[i] = s
  end
  for i = 1, 50 do u[i] = v[i] end
end
local vv = 0
for i = 1, 50 do vv = vv + u[i] * u[i] end
print("7", string.format("%.9f", vv), math.type(u[1]))

-- 8. a signalling NaN that collides with the encoding round-trips as a float
local bits = string.pack("<i8", 0x7FF4000000000005)
local f = string.unpack("<d", bits)
local t8 = {0.5, 0.5}
t8[1] = f
print("8", math.type(t8[1]), t8[1] ~= t8[1])

-- 9. tables rehoisted every iteration: the guard checks the table's tag flag
-- once, then its reads trust it; an integer stored back leaves the fast path
local rows = { {0, 1, 2.5}, {1.5, 2.5, 3.5}, {4, 5.5, 6} }
local function step(rows, n, dt)
  local s = 0.0
  for i = 1, n do
    local r = rows[i]
    s = s + r[1] * dt + r[2] - r[3]
    r[1] = r[1] + dt
  end
  return s
end
for k = 1, 3 do print("9 step", k, step(rows, 3, 0.5)) end
local function stepi(rows, n)
  local s = 0.0
  for i = 1, n do
    local r = rows[i]
    s = s + r[2] * 0.5 + r[3]
    r[2] = 7
    s = s + r[2] * 1.0 + r[3]
  end
  return s
end
print("9 stepi", stepi(rows, 3), stepi(rows, 3), math.type(rows[1][2]), rows[1][2], math.type(rows[1][1]))
rows[2][3] = 1 << 40
print("9 big", step(rows, 3, 0.25), math.type(rows[2][3]), rows[2][3])
