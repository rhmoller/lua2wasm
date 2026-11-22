-- A store into a library table thaws it: later calls see the new function.
print(string.rep("ab", 2))
string.rep = function(s, n) return "patched " .. s .. n end
print(string.rep("ab", 2))
print(math.floor(2.5), ("x"):rep(3))
