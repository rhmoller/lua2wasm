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
