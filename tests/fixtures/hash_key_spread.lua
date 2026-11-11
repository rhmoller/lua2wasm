-- Number keys spread over the hash index whatever their structure. An
-- integer used to hash to itself and a float to the xor of its two words,
-- and the index takes the low bits: keys that differ only above them — grid
-- coordinates packed as x * 65536 + y, multiples of a power of two, halves
-- and tenths (a small float's low mantissa bits are zero) — shared a handful
-- of slots and every lookup walked the pile: 4096 packed coordinates read
-- 200 times slower than 4096 scattered integers. And a run of consecutive
-- integers filled a run of slots, which any other key hashing into it had to
-- walk to its end.
--
-- Times are compared with each other inside this run (a healthy table
-- against each case), so the check holds on any machine and under any
-- compiler flags.
local clock = os.clock

-- The fastest of five runs: a collection or a tier-up lands in some, not all.
local function best(f)
  local b, sum = math.huge, 0
  for _ = 1, 5 do
    local dt, s = f()
    if dt < b then b = dt end
    sum = s
  end
  return b, sum
end
-- ten times the reference, plus 2 ms for the clock's own noise
local function close_to(dt, ref) return dt <= 10 * ref + 0.002 end

-- 4096 keys of one family, read back four times over.
local N = 4096
local function probe(keyof)
  return function()
    local t = {}
    for i = 1, N do t[keyof(i)] = i end
    local t0 = clock()
    local s = 0
    for _ = 1, 4 do
      for i = 1, N do s = s + t[keyof(i)] end
    end
    return clock() - t0, s
  end
end

local scattered = probe(function(i) return i * 7919 + 100000 end)
local families = {
  {"packed x*65536+y", function(i) return (i // 64) * 65536 + i % 64 end},
  {"packed y*65536+x*256", function(i) return (i % 64) * 65536 + (i // 64) * 256 end},
  {"multiples of 4096", function(i) return i * 4096 end},
  {"multiples of 2^20", function(i) return i << 20 end},
  {"negative multiples", function(i) return -i * 65536 end},
  {"high word only", function(i) return i << 32 end},
  {"halves", function(i) return i + 0.5 end},
  {"tenths", function(i) return i * 0.1 end},
  {"large floats", function(i) return i * 1e300 end},
  {"small floats", function(i) return i * 1e-300 end},
}

best(scattered) -- warm up
local ref, rsum = best(scattered)
print("scattered", rsum)
for _, f in ipairs(families) do
  local dt, sum = best(probe(f[2]))
  print(f[1], sum, close_to(dt, ref))
end

-- 200 string keys read 100 times over, in a table that also holds a run of
-- consecutive integers (in the hash part: the run doesn't start at 1).
local function beside(n_ints)
  return function()
    local t = {}
    for i = 1, n_ints do t[10000 + i] = i end
    local names = {}
    for i = 1, 200 do names[i] = "name" .. i; t[names[i]] = i end
    local t0 = clock()
    local s = 0
    for _ = 1, 100 do
      for i = 1, 200 do s = s + t[names[i]] end
    end
    return clock() - t0, s
  end
end
best(beside(0))
local sref, ssum = best(beside(0))
print("strings alone", ssum)
for _, n in ipairs({4000, 30000}) do
  local dt, sum = best(beside(n))
  print("strings beside " .. n .. " integers", sum, close_to(dt, sref))
end

-- Two runs of integers in one table: a range and its negatives, and two
-- ranges a power of two apart.
local function two_runs(other)
  return function()
    local t = {}
    for i = 5000, 9000 do t[i] = i; t[other(i)] = -i end
    local t0 = clock()
    local s = 0
    for _ = 1, 4 do
      for i = 5000, 9000 do s = s + t[i] + t[other(i)] end
    end
    return clock() - t0, s
  end
end
for _, r in ipairs({{"i and -i", function(i) return -i end},
                    {"i and i + 16384", function(i) return i + 16384 end},
                    {"i and i + 2^32", function(i) return i + (1 << 32) end}}) do
  local dt, sum = best(two_runs(r[2]))
  print(r[1], sum, close_to(dt, 2 * ref))
end

-- Equal keys still meet: an integer and the float of the same value are one
-- key, however wide, and a float outside the integers' range is its own.
local t = {}
local ints = {0, 1, -1, 3, 1 << 29, 1 << 30, -(1 << 30), 1 << 31, 1 << 40, -(1 << 40),
              1 << 53, (1 << 53) + 1, 1 << 62, math.maxinteger, math.mininteger}
for i, k in ipairs(ints) do t[k] = i end
for i, k in ipairs(ints) do
  local f = k + 0.0
  print(k, t[k], t[f], math.tointeger(f) == k)
end
t[-0.0] = "zero"
print(t[0], t[0.0], t[-0.0])
t[2^63] = "2^63"
t[-2^63] = "-2^63"
print(t[2^63], t[math.mininteger], t[math.maxinteger])
t[0.5] = "half"
t[1e100] = "big"
print(t[0.5], t[1 / 2], t[1e100], t[10.0 ^ 100], t[0.25])
local n = 0
for _ in pairs(t) do n = n + 1 end
print(n)
