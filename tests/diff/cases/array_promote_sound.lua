-- Soundness and promotion tests for unobservable int-to-float array promotion.

-- 1. Promotable: list constructor with exact ints + floats, only float-coercing uses
local a = {0, 1, -2, 2.5}
local s = 0.0
for i = 1, 4 do
  s = s + a[i]
end
local d = a[2] / 2 + math.sqrt(a[4])
print(string.format("%.4f %.4f %s", s, d, tostring(a[1] < a[4])))

-- 2. Promotable: empty table filled with int 1 then overwritten with floats
local u = {}
for i = 1, 5 do u[i] = 1 end
for i = 1, 5 do u[i] = u[i] * 0.5 + 0.25 end
local sum = 0.0
for i = 1, 5 do sum = sum + u[i] end
print(string.format("%.4f", sum))

-- 3. Promotable via helper parameter passing exact int literal
local p = {}
local function set_p(idx, v) p[idx] = v end
for i = 1, 4 do set_p(i, 300) end
p[2] = 1.5
local ps = 0.0
for i = 1, 4 do ps = ps + p[i] end
print(string.format("%.2f", ps))

-- 4. Non-promotable: math.type observes subtype
local t_mt = {1, 2.5}
print(math.type(t_mt[1]), math.type(t_mt[2]))

-- 5. Non-promotable: tostring observes subtype
local t_ts = {1, 2.5}
print(tostring(t_ts[1]), tostring(t_ts[2]))

-- 6. Non-promotable: integer division, modulo, bitwise
local t_op = {7, 2.5}
print(t_op[1] // 2, t_op[1] % 3, t_op[1] & 5, t_op[1] | 8, ~t_op[1])

-- 7. Non-promotable: string.format %d
local t_fmt = {42, 1.5}
print(string.format("%d %.1f", t_fmt[1], t_fmt[2]))

-- 8. Non-promotable: unary minus on 0 distinguishes -0 (int, +0.0) vs -0.0
local t_neg = {0, 1.5}
print(1 / (-t_neg[1]) > 0, math.type(-t_neg[1]))

-- 9. Non-promotable: integer > 2^53 (not exact in f64)
local t_big = {9007199254740993, 1.5}
print(t_big[1] == 9007199254740993, t_big[1] - 9007199254740992)

-- 10. Non-promotable: int + int crossing 2^53
local t_add = {9007199254740992, 1.5}
local r_add = t_add[1] + 1
print(r_add == 9007199254740993, math.type(r_add))

-- 11. Non-promotable: transitive flow through local and function return
local t_tr = {5, 1.5}
local function get_tr(k) return t_tr[k] end
local v_tr = get_tr(1)
print(math.type(v_tr), tostring(v_tr))

-- 12. Non-promotable: numeric for start from array element
local t_for = {1, 2.5}
local kinds = {}
for i = t_for[1], 2 do kinds[#kinds + 1] = math.type(i) end
print(kinds[1], kinds[2])

-- 13. Non-promotable: ipairs / table.concat observe integer formatting
local t_cat = {1, 2, 3.5}
print(table.concat(t_cat, ","))
local t_ip = {10, 2.5}
for k, v in ipairs(t_ip) do
  print(k, math.type(v), tostring(v))
end
