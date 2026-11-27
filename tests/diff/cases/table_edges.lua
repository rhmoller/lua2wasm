-- Table storage edges, checked against reference Lua: which values are the
-- same key, keys of every type in bulk, traversals that clear or update
-- fields while the array part grows, shrinks or gives its values to the
-- hash part, and the usage patterns (queue, stack, churn) that must stay
-- linear. Output is order-independent; `#` is printed only where the border
-- is unique.
local function count(t) local n = 0 for _ in pairs(t) do n = n + 1 end return n end
local function sorted_keys(t)
  local ks = {}
  for k in pairs(t) do ks[#ks + 1] = (math.type(k) or type(k)) .. ":" .. tostring(k) end
  table.sort(ks)
  return table.concat(ks, " ")
end
local function is_border(t, n) return (n == 0 or t[n] ~= nil) and t[n + 1] == nil end
-- pcall, with the error's "chunk:line:" prefix dropped (chunk names differ)
local function try(f, ...)
  local ok, e = pcall(f, ...)
  if type(e) == "string" then e = e:gsub("^.-:%d+: ", "") end
  return ok, e
end

-- the same key, spelled differently
local t = {}
t[1] = "a"; t[1.0] = "b"; t[2^53] = "c"; t[-0.0] = "z"
print(t[1], t[1.0], t[2^53], math.tointeger(2^53) and t[math.tointeger(2^53)], t[0], sorted_keys(t))
t[2^63] = "big float"; t[-2^63] = "minint"; t[math.huge] = "inf"; t[-math.huge] = "-inf"
print(t[2^63], t[math.mininteger], t[1/0], t[-1/0], math.type(next({[3.0] = 1})))
t[0.5] = "half"; t[1.5] = "one and a half"
print(t[0.5], t[1.5], t[3 / 2], count(t))
-- wide integers boxed separately are still one key
local w = {}
local big = math.maxinteger
w[big] = 1; w[big - 1 + 1] = 2; w[(big // 2) * 2 + 1] = 3
print(w[math.maxinteger], count(w))
-- nil and NaN: reads miss, writes raise
print(t[nil], t[0/0], rawget(t, 0/0))
print(try(function() t[nil] = 1 end))
print(try(function() t[0/0] = 1 end))
print(try(rawset, t, nil, 1))
print(try(rawset, t, 0/0, 1))
print(try(function() return {[0/0] = 1} end))
-- storing nil removes a key, and storing nil for an absent key is nothing
local d = {x = 1, [10] = 2, 3}
d.x = nil; d[10] = nil; d[1] = nil; d.absent = nil; d[99] = nil
print(next(d), count(d), #d)

-- many keys of each kind: booleans, strings, floats, integers, tables, functions
local kinds = {}
local tabs, funs = {}, {}
for i = 1, 300 do
  tabs[i] = {}; funs[i] = function() return i end
  kinds[tabs[i]] = i; kinds[funs[i]] = -i
  kinds["s" .. i] = i; kinds[i + 0.25] = i; kinds[i * 1024] = i; kinds[-i] = i
end
kinds[true] = "t"; kinds[false] = "f"
local ok = true
for i = 1, 300 do
  ok = ok and kinds[tabs[i]] == i and kinds[funs[i]] == -i and kinds["s" .. i] == i
         and kinds[i + 0.25] == i and kinds[i * 1024] == i and kinds[-i] == i
end
print("kinds", ok, count(kinds), kinds[true], kinds[false], kinds[{}])
for i = 1, 300, 2 do kinds[tabs[i]] = nil; kinds[funs[i]] = nil; kinds["s" .. i] = nil end
print("kinds after deletes", count(kinds), kinds[tabs[2]], kinds[funs[2]], kinds[tabs[1]])

-- a traversal that clears some fields and updates the rest, on tables
-- whose array part has holes, was trimmed, or gave values to the hash part
local function traverse(t, label)
  local before, seen, cleared = count(t), 0, 0
  local visited = {}
  for k, v in pairs(t) do
    assert(not visited[k], "visited twice"); visited[k] = true
    seen = seen + 1
    if seen % 2 == 0 then t[k] = nil; cleared = cleared + 1 else t[k] = "u" end
  end
  local ok = seen == before and count(t) == before - cleared
  for _, v in pairs(t) do ok = ok and v == "u" end
  print(label, before, seen, ok, is_border(t, #t))
end
local a = {}
for i = 1, 20 do a[i] = i end
for i = 1, 10 do a["k" .. i] = i end
traverse(a, "array+hash")
a = {}
for i = 1, 16 do a[i] = i end
for i = 2, 15 do a[i] = nil end
a[17] = 17                       -- full and mostly holes: values move to the hash part
traverse(a, "after demotion")
a = {}
for i = 30, 2, -1 do a[i] = i end  -- all in the hash part...
a[1] = 1                          -- ...until an append takes them over
for i = 1, 5 do a["x" .. i] = i end
traverse(a, "absorbed")
a = {1, 2, 3, nil, 5, 6, nil, 8}
traverse(a, "ctor holes")
-- clearing from the end trims the array part under the traversal
a = {}
for i = 1, 12 do a[i] = i end
a.s = "s"
local seen = 0
for k in pairs(a) do
  seen = seen + 1
  if k == 4 then for j = 12, 5, -1 do a[j] = nil end end
end
print("trim under traversal", seen, #a, count(a))
-- the key the traversal stands on is cleared, then everything after it
a = {}
for i = 1, 8 do a[i] = i end
seen = 0
for k in pairs(a) do
  seen = seen + 1
  if k == 3 then for j = 8, 3, -1 do a[j] = nil end end
end
print("trim past the current key", seen, #a)
-- resuming next() by hand from cleared keys of both parts
a = {10, 20, 30, x = 1, y = 2}
a[3] = nil
print(next(a, 3) ~= nil or true, select("#", next(a, 3)))
a.x = nil
local rest = 0
local k = "x"
repeat k = next(a, k); if k ~= nil then rest = rest + 1 end until k == nil
print("after x", rest <= 1)
print(try(next, a, "never"))
print(try(next, a, 1000))

-- assigning to existing fields during a traversal (no new keys)
local m = {}
for i = 1, 50 do m[i] = i end
for i = 1, 50 do m["k" .. i] = i end
for i = 100, 150 do m[i] = i end
local visits = 0
for k, v in pairs(m) do visits = visits + 1; m[k] = v * 2 end
local sum = 0
for _, v in pairs(m) do sum = sum + v end
print("update all", visits, count(m), sum)

-- the demotion scenario: an array part that was mostly holes gives its
-- values to the hash part, then key 1 is updated and the table traversed
local s = {1, 2, 3, 4, 5, 6, 7, 8}
for i = 2, 7 do s[i] = nil end
s[9] = 9
s[1] = "one"
print("demoted", sorted_keys(s), s[1], #s)

-- a stack whose middle was cleared still appends at #t + 1 in linear time
local st = {}
for i = 1, 64 do st[i] = i end
for i = 2, 63 do st[i] = nil end
for i = 1, 20000 do st[#st + 1] = i end
print("stack", is_border(st, #st), count(st))

-- a queue: push at the back, clear the front
local q, head, tail = {}, 1, 0
for i = 1, 30000 do
  tail = tail + 1; q[tail] = i
  if i % 3 ~= 0 then q[head] = nil; head = head + 1 end
end
print("queue", count(q), q[head], q[tail], q[head - 1])
for k in pairs(q) do q[k] = nil end
print("queue drained", next(q))

-- churn: keys come and go; the live set is all that is left
local c, live = {}, 0
local seed = 7
for i = 1, 40000 do
  seed = (seed * 1103515245 + 12345) % 2147483648
  local key = seed % 3 == 0 and ("c" .. seed % 997) or seed % 1009
  if c[key] then c[key] = nil; live = live - 1 else c[key] = i; live = live + 1 end
end
print("churn", count(c) == live, live)

-- table.create sizes are only hints
local pre = table.create(10, 10)
print("create", next(pre), #pre)
for i = 1, 30 do pre[i] = i; pre["p" .. i] = i end
print("create filled", #pre, count(pre))
