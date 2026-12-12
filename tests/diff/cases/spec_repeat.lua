-- Restartable versions of repeat ... until loops over numeric array elements:
-- integer and float reads, break, return, restart on a hole/string, and a
-- swap loop in the shape of fannkuch.

-- integer flip/reverse repeat loop (fannkuch shape)
local function flips(p)
  local q = {}
  for i = 1, #p do q[i] = p[i] end
  local q1 = q[1]
  local n = 0
  repeat
    local qq = q[q1]
    if qq == 1 then return n + 1 end
    q[q1] = q1
    if q1 >= 4 then
      local i, j = 2, q1 - 1
      repeat
        q[i], q[j] = q[j], q[i]
        i = i + 1
        j = j - 1
      until i >= j
    end
    q1 = qq
    n = n + 1
  until false
end
print(flips({3, 4, 2, 1, 5}), flips({5, 3, 2, 4, 1}))

-- float accumulation in a repeat loop, restarting past a non-number/hole
local function sum_until(a, n)
  local i, s = 1, 0
  repeat
    local v = a[i]
    if v then s = s + v end
    i = i + 1
  until i > n
  return s
end
local f = {1.5, 2.5, 3.0, nil, 4.5, 5.5}
print(sum_until(f, 6))

-- repeat with a local declared in body used in `until`, and break
local function find_gt(a, lim)
  local i = 0
  repeat
    i = i + 1
    local v = a[i]
    if not v then break end
  until v > lim
  return i
end
print(find_gt({1, 3, 5, 9, 12}, 6), find_gt({1, 2, 3}, 10))
