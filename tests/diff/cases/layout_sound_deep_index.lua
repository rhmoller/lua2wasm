-- Soundness of the table-layout analysis (layout.c): an __index or
-- __newindex chain deeper than the analysis follows still runs its handlers.
local last = setmetatable({x = 1}, {__index = function(t, k) t.x = 0.5; return 7 end})
local t = setmetatable({}, {__index = setmetatable({}, {__index = setmetatable({}, {__index =
          setmetatable({}, {__index = setmetatable({}, {__index = setmetatable({}, {__index =
          setmetatable({}, {__index = last})})})})})})})
print(t.y, last.x, math.type(last.x))
local sink = {x = 1}
local h = setmetatable({}, {__newindex = function(_, k, v) sink.x = v end})
local s = setmetatable({}, {__newindex = setmetatable({}, {__newindex = setmetatable({}, {__newindex =
          setmetatable({}, {__newindex = setmetatable({}, {__newindex = setmetatable({}, {__newindex =
          setmetatable({}, {__newindex = h})})})})})})})
s.y = 0.5
print(sink.x, math.type(sink.x))
