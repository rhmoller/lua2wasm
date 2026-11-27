-- xfail: os.time doesn't write the normalized fields back into its table.
-- When fixed, the layout analysis must model those integer stores
-- (layout.c, os.time).
local d = {year = 2020, month = 1, day = 32, hour = 12}
os.time(d)
print(d.month, d.day, math.type(d.day))
