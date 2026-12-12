-- Dense typed array parts (AK_FLOAT and AK_INT): birth on append and list
-- constructors, in-kind overwrites and growth, tail-pop staying dense,
-- demotion on holes and cross-type writes, wide 64-bit ints, stdlib ops,
-- pairs/ipairs/next, and metatables.

-- 1. Dense int array: append, overwrite, tail-pop, grow, wide 64-bit ints
local a = {}
for i = 1, 20 do a[i] = i * 3 end
a[5] = math.maxinteger
a[6] = math.mininteger
print(#a, a[1], a[5], a[6], a[20], math.type(a[5]), math.type(a[6]))
a[20] = nil
a[19] = nil
print(#a, a[18], a[19])
a[19] = 999
print(#a, a[19])

-- 2. Dense float array: append, overwrite, tail-pop, grow
local f = {}
for i = 1, 15 do f[i] = i * 0.5 end
f[3] = -0.0
print(#f, f[1], f[3], f[15], math.type(f[1]), math.type(f[15]))
f[15] = nil
print(#f, f[14], f[15])
f[15] = 7.25
print(#f, f[15])

-- 3. List constructors: pure int, pure float, mixed
local li = {10, 20, 30, math.maxinteger}
local lf = {1.5, 2.5, 3.5}
print(li[1], li[4], math.type(li[4]), lf[2], math.type(lf[2]))

-- 4. Demotion from AK_INT: interior hole, float write, string write
local d1 = {1, 2, 3, 4, 5}
d1[2] = nil
print(d1[1], d1[2], d1[3], d1[5])
d1[2] = 2.5
print(d1[2], math.type(d1[2]), math.type(d1[3]))
d1[4] = "four"
print(d1[1], d1[2], d1[3], d1[4], d1[5])

-- 5. Demotion from AK_FLOAT: interior hole, int write, string write
local d2 = {1.0, 2.0, 3.0, 4.0}
d2[2] = 99
print(d2[1], d2[2], d2[3], math.type(d2[1]), math.type(d2[2]))
d2[3] = nil
print(d2[2], d2[3], d2[4])

-- 6. pairs / next / ipairs over dense int & float arrays (incl. tail-pop during next)
local si, sf = 0, 0.0
for k, v in pairs(li) do si = si + k end
for k, v in ipairs(lf) do sf = sf + v end
print(si, sf)
local nt = {10, 20, 30}
local k1, v1 = next(nt, nil)
local k2, v2 = next(nt, k1)
nt[3] = nil
local k3, v3 = next(nt, k2)
print(k1, v1, k2, v2, k3, v3)

-- 7. table library ops on dense arrays
local t1 = {5, 1, 4, 2, 3}
table.sort(t1)
print(table.concat(t1, ","))
table.insert(t1, 3, 99)
print(table.concat(t1, ","))
local rem = table.remove(t1, 3)
print(rem, table.concat(t1, ","))
local t2 = {0, 0, 0, 0, 0}
table.move(t1, 1, 5, 1, t2)
print(table.concat(t2, ","))
local u1, u2, u3 = table.unpack(lf)
print(u1, u2, u3)

-- 8. Metatable __index / __newindex on dense array
local mt_hits = 0
local mt = setmetatable({10, 20, 30}, {
  __index = function(_, k) mt_hits = mt_hits + 1; return k * 100 end,
  __newindex = function(t, k, v) mt_hits = mt_hits + 10; rawset(t, k, v) end,
})
print(mt[2], mt[5])
mt[2] = 22
mt[4] = 44
print(mt[2], mt[4], mt_hits)
