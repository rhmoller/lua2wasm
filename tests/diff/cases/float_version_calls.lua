-- Float versions of loops (stmt.c) re-enter: when their entry checks fail
-- (an accumulator `local a = 0` holds an integer) one iteration runs
-- generically and the checks run again; past a few failed speculated reads
-- the loop stays generic. They may call pure functions (analysis.c,
-- fn_float_pure), which are called without a call frame.
local function A(i, j)                 -- pure: typed numbers, arithmetic
  local ij = i + j - 1
  return 1.0 / (ij * (ij - 1) * 0.5 + i)
end
local function B(i, j) return A(i, j) * 2 + A(j, i) end   -- pure, calls pure
local function fact(n) if n <= 1 then return 1 end return n * fact(n - 1) end  -- recursive: not pure
local scale = {k = 3}
local function C(i) return i * scale.k end                 -- reads a table: not pure
local hits = 0
local function D(i) hits = hits + 1; return i * 0.5 end    -- assigns an upvalue: not pure

-- (each function here runs more than once: a run-once one's loops are
-- outlined, and outlined loops get no float version)
local function Av(x, y, n)
  for i = 1, n do
    local a = 5                        -- an integer until the first iteration
    for j = 1, n do a = a + x[j] * A(i, j) end
    y[i] = a
  end
end
local function Bv(x, y, n)
  for i = 1, n do
    local a = 0
    for j = 1, n do a = a + x[j] * B(i, j) end
    y[i] = a
  end
end
local u, v = {}, {}
for i = 1, 6 do u[i] = 1 end           -- integers: the first rounds restart
for r = 1, 3 do Av(u, v, 6) Av(v, u, 6) end
print(u[1], u[6], v[3])
local w = {}
for i = 1, 6 do w[i] = i * 0.5 end
Bv(w, v, 6)
Bv(w, v, 6)
print(v[1], v[6])

local function sum(x, n, f)
  local s = 0
  for j = 1, n do s = s + x[j] * f(j) end
  return s
end
print(sum(w, 6, fact), sum(w, 6, C), sum(w, 6, D), sum(w, 6, D), hits)

-- an array of integers: every speculated read fails, until the loop stays generic
local ints = {}
for i = 1, 40 do ints[i] = i end
local function total(x, n)
  local s = 0.0
  for j = 1, n do s = s + x[j] * 1.5 end
  return s
end
print(total(ints, 40), total(w, 6), total(ints, 40))

-- an error raised inside a pure function in such a loop
local function idiv(a, b) return a // b end
local function divs(x, n, d)
  local s = 0.0
  for j = 1, n do s = s + x[j] + idiv(j, d) end
  return s
end
print(divs(w, 6, 2), (pcall(divs, w, 6, 0)), divs(w, 6, 3))

-- a function with an effect, called before a speculated read: not pure, so
-- the loop gets no float version (one could run the call twice: once in the
-- iteration a failed check restarts, once in the generic loop)
local hits2 = 0
local function E(i) hits2 = hits2 + 1; return i * 0.5 end
local function sumE(x, n)
  local s = 0.0
  for j = 1, n do
    local e = E(j)
    s = s + x[j] * e
  end
  return s
end
local mix = {}
for i = 1, 6 do mix[i] = i % 2 == 0 and i or i * 0.5 end
print(sumE(mix, 6), sumE(mix, 6), hits2)
