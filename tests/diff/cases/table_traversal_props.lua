-- Properties of pairs/next and `#` over randomly built tables, checked
-- against reference Lua. Each round builds a table through a random mix of
-- appends, front and back deletes, sparse stores and field stores (so its
-- array part grows, gets holes, is trimmed and gives values to the hash
-- part), then runs a traversal that clears some fields and updates the
-- others. Properties checked in every round:
--   - every key present at the start is visited exactly once;
--   - the cleared keys are gone, the others hold their updated values;
--   - `#` is a border before and after;
--   - a second traversal sees exactly the surviving keys.
-- A key list kept in a plain sequence is the model; output is per-round
-- counts only, so the traversal order never shows.
local seed = 99
local function rnd(n) seed = (seed * 1103515245 + 12345) % 2147483648; return seed % n end
local function is_border(t, n) return (n == 0 or t[n] ~= nil) and t[n + 1] == nil end

local failures = 0
local function check(cond, what, round)
  if not cond then failures = failures + 1; print("FAIL", round, what) end
end

for round = 1, 200 do
  local t, head, tail = {}, 1, 0
  for _ = 1, rnd(400) do
    local op = rnd(10)
    if op < 4 then tail = tail + 1; t[tail] = tail                 -- append
    elseif op == 4 then if head <= tail then t[head] = nil; head = head + 1 end  -- pop front
    elseif op == 5 then if tail >= head then t[tail] = nil; tail = tail - 1 end  -- pop back
    elseif op == 6 then t[rnd(500) + 1] = round                    -- sparse integer
    elseif op == 7 then t["f" .. rnd(40)] = round                  -- field
    elseif op == 8 then t[rnd(60) + 0.5] = round                   -- float
    else t[tail + 1 + rnd(3)] = -1 end                             -- just past the end
  end
  check(is_border(t, #t), "border before", round)

  -- the model: the keys present now, with their values
  local keys, vals = {}, {}
  for k, v in pairs(t) do keys[#keys + 1] = k; vals[#keys] = v end
  local n = #keys

  local visits, cleared, dup = {}, {}, false
  -- which keys the traversal clears depends on the key, not on the order
  local doom = rnd(3) + 2
  local function doomed(k)
    local n = type(k) == "number" and math.floor(k) or tonumber(k:sub(2))
    return n % doom == 0
  end
  local i = 0
  for k, v in pairs(t) do
    i = i + 1
    if visits[k] then dup = true end
    visits[k] = true
    check(t[k] == v, "value seen", round)
    if doomed(k) then t[k] = nil; cleared[k] = true
    else t[k] = "u" end
  end
  check(not dup, "visited twice", round)

  local missed, wrong = 0, 0
  for j = 1, n do
    local k = keys[j]
    if not visits[k] then missed = missed + 1 end
    if cleared[k] then
      if t[k] ~= nil then wrong = wrong + 1 end
    elseif t[k] ~= "u" then wrong = wrong + 1 end
  end
  check(missed == 0, "key missed", round)
  check(wrong == 0, "wrong contents", round)
  check(is_border(t, #t), "border after", round)

  local after, ncleared = 0, 0
  for _ in pairs(t) do after = after + 1 end
  for _ in pairs(cleared) do ncleared = ncleared + 1 end
  check(after == n - ncleared, "second traversal", round)
  print(round, n, i, ncleared, after)
end
print("failures", failures)
