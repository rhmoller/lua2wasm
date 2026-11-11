-- The hash part under churn: each case runs three times and the third run
-- is timed, as in ops.lua.
-- Compare with reference Lua: scripts/micro.sh bench/micro/hash.lua
local clock = os.clock
local function bench(name, f)
  f(); f()
  local t = clock()
  local r = f()
  print(string.format("%-30s %8.1f ms   %s", name, (clock() - t) * 1000, tostring(r)))
end
local N = 200000

-- Insert key i, delete key i - w: every insert is a new key and w stay live.
local function slide(w)
  return function()
    local t = {}
    local base = 1000000
    for i = 1, w do t[base + i * 7] = true end
    for i = w + 1, w + N do
      t[base + i * 7] = true
      t[base + (i - w) * 7] = nil
    end
    local live = 0
    for _ in pairs(t) do live = live + 1 end
    return live
  end
end
bench("window of 10 new keys", slide(10))
bench("window of 400 new keys", slide(400))
bench("window of 511 new keys", slide(511))
bench("window of 1023 new keys", slide(1023))
bench("window of 3000 new keys", slide(3000))
bench("window of 4095 new keys", slide(4095))

-- A set whose members leave and come back, half of them present.
local function cycle(make_key)
  return function()
    local keys = {}
    for i = 1, 1000 do keys[i] = make_key(i) end
    local t = {}
    for i = 1, N do
      t[keys[i % 1000 + 1]] = i
      t[keys[(i + 500) % 1000 + 1]] = nil
    end
    local live = 0
    for _ in pairs(t) do live = live + 1 end
    return live
  end
end
bench("1000 string keys in and out", cycle(function(i) return "k" .. i end))
bench("1000 sparse ints in and out", cycle(function(i) return i * 1000003 end))
bench("1000 table keys in and out", cycle(function() return {} end))

-- Number keys by structure: 4096 keys in the hash part, read back N times.
local function lookups(keyof)
  return function()
    local t = {}
    for i = 1, 4096 do t[keyof(i)] = i end
    local s = 0
    for _ = 1, N // 4096 do
      for i = 1, 4096 do s = s + t[keyof(i)] end
    end
    return s
  end
end
bench("scattered ints i*7919", lookups(function(i) return i * 7919 + 100000 end))
bench("consecutive ids 1e6+i", lookups(function(i) return 1000000 + i end))
bench("packed x*65536+y", lookups(function(i) return (i // 64) * 65536 + i % 64 end))
bench("multiples of 4096", lookups(function(i) return i * 4096 end))
bench("multiples of 2^20", lookups(function(i) return i << 20 end))
bench("halves i+0.5", lookups(function(i) return i + 0.5 end))
bench("tenths i*0.1", lookups(function(i) return i * 0.1 end))

-- Other keys in a table that holds a run of consecutive integers (in the
-- hash part: the run doesn't start at 1).
bench("200 strings beside 30000 ints", function()
  local t = {}
  for i = 1, 30000 do t[10000 + i] = i end
  local names = {}
  for i = 1, 200 do names[i] = "name" .. i; t[names[i]] = i end
  local s = 0
  for _ = 1, 100 do
    for i = 1, 200 do s = s + t[names[i]] end
  end
  return s
end)
bench("t[i] and t[-i], 4000 each", function()
  local t = {}
  for i = 5000, 9000 do t[i] = i; t[-i] = -i end
  local s = 0
  for _ = 1, 5 do
    for i = 5000, 9000 do s = s + t[i] - t[-i] end
  end
  return s
end)
