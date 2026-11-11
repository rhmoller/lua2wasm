-- The hash part's index keeps six bits of each key's hash beside the key's
-- position, and a lookup compares those bits before it looks at the key.
-- None of that may show: a key is found if and only if it is in the table,
-- whatever other keys share its slot or its six bits, and through every
-- growth, deletion and rebuild of the index.

-- The runtime's hash of a small non-negative integer ($hash_mix), so that
-- keys can be picked by where they land. (Should the runtime's hash change,
-- everything here still has to hold; it only stops being aimed.)
local function mix(h)
  h = h ~ (h >> 16); h = (h * 0x7feb352d) & 0xFFFFFFFF
  h = h ~ (h >> 15); h = (h * 0x846ca68b) & 0xFFFFFFFF
  return h ~ (h >> 16)
end
local LIMIT = 200000
local hash = {}
for k = 1, LIMIT do hash[k] = mix(k) end

-- One slot. Keys whose hashes agree in the low ten bits all start at the same
-- slot of an index of up to 1024, so this table is a single chain: its keys
-- are told apart by their six bits, and where those agree too, by the key.
local family, tags, ntags = {}, {}, 0
for k = 1, LIMIT do
  if hash[k] & 1023 == 341 then
    family[#family + 1] = k
    local tag = hash[k] >> 26
    if not tags[tag + 1] then tags[tag + 1] = true; ntags = ntags + 1 end
  end
end
print("family", #family, "distinct tags", ntags)

local t, member = {}, {}   -- member[i]: is family[i] in t (kept in an array part)
local function sweep(label)
  local hits, bad = 0, 0
  for i, k in ipairs(family) do
    local v = t[k]
    if member[i] then
      hits = hits + 1
      if v ~= k * 3 + 1 then bad = bad + 1 end
    elseif v ~= nil then
      bad = bad + 1
    end
  end
  local n = 0
  for _ in pairs(t) do n = n + 1 end
  print(label, hits, n, bad)
end
for i, k in ipairs(family) do
  member[i] = i <= 120
  if member[i] then t[k] = k * 3 + 1 end
end
sweep("one slot, 120 keys")
for i, k in ipairs(family) do
  if i <= 120 and i % 3 == 0 then t[k] = nil; member[i] = false end
end
sweep("a third deleted")
for i, k in ipairs(family) do   -- the index is rebuilt on the way: positions move
  if i > 120 then t[k] = k * 3 + 1; member[i] = true end
end
sweep("the rest inserted")
for i, k in ipairs(family) do
  if i <= 120 and i % 3 == 0 then t[k] = k * 3 + 1; member[i] = true end
end
sweep("the deleted back")

-- The two ends of the six bits: all clear (the entry is the position alone)
-- and all set. Every other integer below LIMIT is looked up and missed.
t = {}
local n, hits, bad = 0, 0, 0
for k = 1, LIMIT do
  local tag = hash[k] >> 26
  if tag == 0 or tag == 63 then t[k] = -k; n = n + 1 end
end
for k = 1, LIMIT do
  local tag = hash[k] >> 26
  local v = t[k]
  if tag == 0 or tag == 63 then
    hits = hits + 1
    if v ~= -k then bad = bad + 1 end
  elseif v ~= nil then
    bad = bad + 1
  end
end
print("tags 0 and 63", n, hits, bad)

-- Growth, with every kind of number key and strings, each key made anew for
-- every lookup (so nothing matches by being the same object). Checked in full
-- at each size just before the index is rebuilt and just after.
local function key(i)
  local kind = i % 4
  if kind == 0 then return i * 7919 + 100000   -- a small integer
  elseif kind == 1 then return "k" .. i        -- a string
  elseif kind == 2 then return i + 0.5         -- a float
  else return (i << 33) + i end                -- an integer past 32 bits
end
t = {}
local N, checks, lookups = 70000, 0, 0
bad = 0
for i = 1, N do
  t[key(i)] = i
  if i & (i + 1) == 0 or i & (i - 1) == 0 or i == N then
    checks = checks + 1
    for j = 1, i do
      if t[key(j)] ~= j then bad = bad + 1 end
    end
    for j = i + 1, i + 200 do
      if t[key(j)] ~= nil then bad = bad + 1 end
    end
    lookups = lookups + i + 200
  end
end
n = 0
for _ in pairs(t) do n = n + 1 end
print("growth", n, checks, lookups, bad)

-- Records: string keys in shapes shared between tables, up to the size where
-- a table takes a private copy of its shape, and past it.
hits, bad = 0, 0
local misses = 0
for size = 1, 40 do
  local r = {}
  for i = 1, size do r["f" .. i] = i * size end
  for i = 1, 45 do
    local v = r["f" .. i]
    if i <= size then
      if v == i * size then hits = hits + 1 else bad = bad + 1 end
    elseif v == nil then
      misses = misses + 1
    else
      bad = bad + 1
    end
  end
end
print("records", hits, misses, bad)
local r = {}
for i = 1, 40 do r["f" .. i] = i end
print(r.f1, r.f32, r.f33, r.f40, r.f41, r.nope)

-- A window of 300 live keys sliding over 6000: every insert is a new key,
-- every delete leaves a dead entry for the next rebuild to drop.
t = {}
local w = 300
bad = 0
for i = 1, 6000 do
  t[i * 7 + 1000000] = i
  if i > w then t[(i - w) * 7 + 1000000] = nil end
  if i % 257 == 0 then
    for j = i - 2 * w, i + w do
      local want = (j >= 1 and j > i - w and j <= i) and j or nil
      if t[j * 7 + 1000000] ~= want then bad = bad + 1 end
    end
  end
end
n = 0
for _ in pairs(t) do n = n + 1 end
print("window", n, bad)
