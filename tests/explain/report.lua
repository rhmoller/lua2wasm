-- --explain: a small program with typical slow paths (report.txt, report.jsonl).
local function lerp(a, b, t)
  return a + (b - a) * t
end

local sum = 0
local pts = {}
for i = 1, 100 do
  pts[i] = {x = i * 0.5, y = i}
end
for i = 1, #pts do
  local p = pts[i]
  sum = sum + p.x * 0.5
  sum = sum + lerp(p.x, p.y, 0.25)
end
local best
for _, p in ipairs(pts) do
  if best == nil or p.y > best then best = p.y end
end
count = 0
for i = 1, 10 do
  count = count + math.floor(i / 3)
end
print(sum, best, count)
