-- String method direct lowering (s:byte) and compiled constant string.format tests.

-- 1. s:byte(i) in loop, negative, out-of-range, string.byte with number
local s = "Hello, Lua 5.5!"
local sum = 0
for i = 1, #s do sum = sum + s:byte(i) end
print("byte_sum", sum, s:byte(1), s:byte(-1), s:byte(0), s:byte(100), string.byte(s, 8), string.byte(123, 2))
local b1, b2, b3 = s:byte(1, 3)
print("byte_multi", b1, b2, b3)

-- 2. Constant string.format: mixed int, float, string, literal percent
print(string.format("%5d:%8.3f:%s%%", 42, 42 / 7, "ok"))
print(string.format("%5d:%8.3f:%s", -7, -1 / 3, "neg"))
print(string.format("%.2f %.2f %s %s", 1.005, -0.0, string.format("%.1f", 0 / 0):gsub("^-", ""), string.format("%.1f", 1 / 0)))

-- 3. Integer flags, bases, precision
print(string.format("%+06d|%-6d|% d|%#x|%#X|%#o|%u|%.4d|[%.0d]", 12, 12, 12, 255, 255, 64, 42, 7, 0))

-- 4. %s with embedded NUL (plain allowed; modified errors) and __tostring
local nul_s = "a\0b"
print("nul_len", #string.format("%s", nul_s))
local ok_nul = pcall(function() return string.format("%5s", nul_s) end)
print("nul_mod", ok_nul)
local mt_obj = setmetatable({}, {__tostring = function() return string.format("obj(%d)", 99) end})
print("meta_s", string.format("[%s] [%-8s]", mt_obj, mt_obj))

-- 5. Nested string.format + evaluation order
local log = {}
local function side(k, v) log[#log + 1] = k; return v end
print(string.format("%d-%s-%.2f", side("a", 10), side("b", "hi"), side("c", 2.5)), table.concat(log, ","))

-- 6. Dynamic error cases still work
local ok_bad1 = pcall(function() return string.format("%d", "notanumber") end)
local ok_bad2 = pcall(function() return string.format("%z", 1) end)
local ok_bad3 = pcall(function() return string.format("%d %d", 1) end)
print("errs", ok_bad1, ok_bad2, ok_bad3)
