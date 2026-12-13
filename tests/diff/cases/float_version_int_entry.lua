-- A float version converts an integer accumulator on entry when its loop
-- starts `a = a <op> <float>`; every way out before that assignment leaves
-- it an integer.
local function A(i, j) local ij = i + j - 1 return 1.0 / (ij * (ij - 1) * 0.5 + i) end

-- the spectralnorm shape: reset to an integer every outer iteration
local function Av(x, y, n)
  for i = 1, n do
    local a = 0
    for j = 1, n do a = a + x[j] * A(i, j) end
    y[i] = a
  end
end
local u, v = {}, {}
for i = 1, 6 do u[i] = 1 end
for k = 1, 3 do Av(u, v, 6) Av(v, u, 6) end
print("av", u[1], v[6], math.type(u[1]))

-- no iteration: still an integer
local function sum(x, n, f)
  local a = 0
  for j = 1, n do a = a + x[j] * f end
  return a
end
local fl = {1.5, 2.5, 3.5}
print("zero", sum(fl, 0, 2.0), math.type(sum(fl, 0, 2.0)))
print("some", sum(fl, 3, 2.0), math.type(sum(fl, 3, 2.0)))
local mixed = {2, 2.5, 3}
print("mixed", sum(mixed, 3, 2.0), sum(mixed, 1, 2.0))

-- both integers: integer addition, however the read speculates
local function plain(x, n)
  local a = 0
  for j = 1, n do a = a + x[j] end
  return a
end
local ints = {5, 6, 7}
print("ints", plain(ints, 3), math.type(plain(ints, 3)), plain(fl, 3), plain(mixed, 3))

-- a check fails before the assignment: the generic iteration sees an integer
local function fdiv(x, n)
  local a = 0
  for j = 1, n do a = a + x[j] // 1 end
  return a
end
print("fdiv", fdiv(ints, 3), math.type(fdiv(ints, 3)), fdiv(fl, 3), fdiv(mixed, 3), math.type(fdiv(mixed, 3)))

-- a string element coerces in the generic iteration
local strs = {"2", 1.5, 2.5}
print("str", sum(strs, 3, 2.0), sum(strs, 1, 2.0))

-- break before any assignment
local function brk(x, n, f)
  local a = 0
  for j = 1, n do
    a = a + x[j] * f
    if a > 4 then break end
  end
  return a
end
print("brk", brk(fl, 3, 2.0), brk(fl, 0, 2.0), math.type(brk(fl, 0, 2.0)))

-- other operators
local function ops(x, n)
  local a, b, c, d = 1, 2, 3, 4
  for j = 1, n do a = a * x[j] end
  for j = 1, n do b = b - x[j] * 0.5 end
  for j = 1, n do c = c / x[j] end
  for j = 1, n do d = d % (x[j] + 0.25) end
  return a, b, c, d
end
print("ops", ops(fl, 3))
print("ops0", ops(fl, 0))
print("ops1", ops(ints, 3))
