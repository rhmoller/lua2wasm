-- Insert/delete churn in the hash part costs O(1) a key whatever the number
-- of live keys. The index used to be rebuilt at exactly the size that sets
-- off the next rebuild, so a table whose live count sat just under a power
-- of two (511, 1023, 4095 ...) paid a whole rebuild on nearly every insert:
-- 1 us a key at 511, 9 us at 4095, against 20 ns one size up.
--
-- Times are compared with each other inside this run — a window of 3000 live
-- keys, which never rebuilt early, against the sizes that did — so the check
-- holds on any machine and under any compiler flags.
local clock = os.clock

-- Insert key i, delete key i - w: every insert is a new key and w stay live.
local function slide(w, n)
  local t = {}
  local base = 1000000
  for i = 1, w do t[base + i * 7] = true end
  local t0 = clock()
  for i = w + 1, w + n do
    t[base + i * 7] = true
    t[base + (i - w) * 7] = nil
  end
  local dt = clock() - t0
  local live, sum = 0, 0
  for k in pairs(t) do live = live + 1; sum = sum + (k - base) // 7 end
  return dt, live, sum
end

-- The fastest of five runs: a collection or a tier-up lands in some, not all.
local function best(w, n)
  local b, live, sum = math.huge, 0, 0
  for _ = 1, 5 do
    local dt, l, s = slide(w, n)
    if dt < b then b = dt end
    live, sum = l, s
  end
  return b, live, sum
end

local N = 20000
best(3000, N) -- warm up
local ref = best(3000, N)
for _, w in ipairs({255, 511, 1023, 2047, 4095}) do
  local dt, live, sum = best(w, N)
  -- ten times the reference, plus 2 ms for the clock's own noise
  print(w, live, sum, dt <= 10 * ref + 0.002)
end

-- The same churn with keys that come back: a set whose members leave and
-- return, half of them present at any time.
local function cycle(n_keys, n)
  local keys = {}
  for i = 1, n_keys do keys[i] = "k" .. i end
  local t = {}
  local t0 = clock()
  for i = 1, n do
    t[keys[i % n_keys + 1]] = i
    t[keys[(i + n_keys // 2) % n_keys + 1]] = nil
  end
  local dt = clock() - t0
  local live = 0
  for _ in pairs(t) do live = live + 1 end
  return dt, live
end
local function best_cycle(n_keys, n)
  local b, live = math.huge, 0
  for _ = 1, 5 do
    local dt, l = cycle(n_keys, n)
    if dt < b then b = dt end
    live = l
  end
  return b, live
end
best_cycle(1500, N)
local cref = best_cycle(1500, N)
for _, nk in ipairs({1022, 2046}) do
  local dt, live = best_cycle(nk, N)
  print(nk, live, dt <= 10 * cref + 0.002)
end
