-- Restartable versions of while loops (stmt.c, emit_while): no counter to
-- resume, and the condition is evaluated again when an iteration restarts
-- (it runs no user code in a version).
local W, H = 12, 9
local grid = {}
for y = 1, H do
  local row = {}
  for x = 1, W do row[x] = {solid = (x * 7 + y * 3) % 5 == 0, seen = 0} end
  grid[y] = row
end
local function flood(sx, sy, mark)              -- no for loop in this function
  local stack, n, count = {{sx, sy}}, 1, 0
  while n > 0 do
    local p = stack[n]; stack[n] = nil; n = n - 1
    local x, y = p[1], p[2]
    if x >= 1 and x <= W and y >= 1 and y <= H then
      local c = grid[y][x]
      if not c.solid and c.seen ~= mark then
        c.seen = mark; count = count + 1
        n = n + 1; stack[n] = {x + 1, y}
        n = n + 1; stack[n] = {x - 1, y}
        n = n + 1; stack[n] = {x, y + 1}
        n = n + 1; stack[n] = {x, y - 1}
      end
    end
  end
  return count
end
print(flood(1, 1, 1), flood(6, 5, 2), flood(2, 2, 1))

-- float accumulation with failing checks, a condition reading an element,
-- break and return inside
local function drain(t, limit)
  local i, s = 1, 0.0
  while i <= #t and t[i] < limit do
    s = s + t[i] * 0.5
    t[i] = t[i] + 1.0
    if s > 40 then break end
    if t[i] == 7.5 then return -1, s end
    i = i + 1
  end
  return i, s
end
local function mk(n, f)
  local t = {}
  for i = 1, n do t[i] = i * 1.5 end
  if f then f(t) end
  return t
end
for r = 1, 2 do
  print(drain(mk(10), 100))
  print(drain(mk(10, function(t) t[3] = 4 end), 100))
  print((pcall(drain, mk(10, function(t) t[5] = nil end), 100)))
  print(drain(mk(10), 9))
  print(drain(mk(4, function(t) t[4] = 6.5 end), 100))
end
