-- A full array part that is mostly holes moves its values to the hash part
-- when an append would grow it. Writing to one of those keys afterwards is
-- an update, not an append: the key must stay where it is, once. (It used
-- to be appended to the array part as well, so pairs saw it twice.)
local function keys(t)
  local ks, n = {}, 0
  for k, v in pairs(t) do n = n + 1; ks[#ks + 1] = tostring(k) .. "=" .. tostring(v) end
  table.sort(ks)
  return n, table.concat(ks, " ")
end

local function demoted()
  local a = {}
  for i = 1, 16 do a[i] = i end
  for i = 2, 15 do a[i] = nil end
  a[17] = 17
  return a
end

local a = demoted()
a[1] = "x"
print("update", #a == 1 or #a == 17, keys(a))

a = demoted()
local n = 0
for k in pairs(a) do
  n = n + 1
  if n % 2 == 0 then a[k] = nil else a[k] = "u" end
end
print("traverse", n, keys(a))

a = demoted()
a[1] = nil
a[1] = "back"
print("delete then store", keys(a))
