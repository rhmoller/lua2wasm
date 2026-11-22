-- Reassigning a builtin's name: calls before see the builtin, calls after the new value.
local function show(...) io.write(table.concat({...}, ","), "\n") end
show(tostring(12), type(1))
tostring = function(v) return "<" .. type(v) .. ">" end
show(tostring(12), type(1))
function type(v) return "T" end
show(tostring(12), type(1))
