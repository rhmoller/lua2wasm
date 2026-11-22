-- getmetatable("").__index is the string table: storing into it changes string.upper.
print(string.upper("abc"))
getmetatable("").__index.upper = function(s) return "UP:" .. s end
print(string.upper("abc"), ("q"):upper())
