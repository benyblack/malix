-- What Lua does, in a few lines: a deterministic script for two builds to say the same of.
local function fib(n) if n < 2 then return n end return fib(n - 1) + fib(n - 2) end
local t = {}
for i = 1, 12 do t[#t + 1] = fib(i) end
print("fib", table.concat(t, ","))

-- closures and higher order functions
local function adder(n) return function(x) return x + n end end
local function tag(name) return function(...) return name .. "<" .. table.concat({ ... }, ",") .. ">" end end
print("closure", adder(40)(2), adder(0.5)(0.25), tag("add")(1, 2), tag("none")())

-- integer and float division, the errors of each
print("intdiv", 7 // 2, -7 // 2, 7 % -3, 2^53 // 1, math.maxinteger + 1 == math.mininteger)
print("float", 10 / 4, 1 / 0, -1 / 0, 0 / 0 ~= 0 / 0, math.pi, string.format("%.10g", 0.1 + 0.2))
print("bad", pcall(function() return 1 // 0 end))
print("tointeger", math.tointeger(3.0), math.tointeger(3.5), 3.0 == 3, "10" + 5, "0x10" + 0)

-- strings and patterns
local s = "the quick brown fox jumps over the lazy dog"
print("upper", s:upper():sub(1, 9), ("ab"):rep(3, "-"), #s, s:len(), s:reverse():sub(-9))
for w in s:gmatch("%a+") do io.write(w:sub(1, 1), ".") end print()
print("gsub", (s:gsub("%s+", "_")), ("2026-12-06"):match("(%d+)-(%d+)-(%d+)"))
print("find", s:find("fox", 1, true), s:find("%s(%a+)%s"), s:byte(1, 3))
print("format", string.format("%5.2f|%-6s|%q|%x|%c", 2.71828, "hi", 'a"b\n', 255, 65))
print("pack", #string.pack("i4i8d", 1, 2, 0.5), string.unpack("i4i8d", string.pack("i4i8d", 1, 2, 0.5)))
print("utf8", utf8.char(0x41, 0xE9, 0x20AC, 0x1F600):len(), #utf8.char(0x41, 0xE9, 0x20AC, 0x1F600), utf8.codepoint("\xE2\x82\xAC"))

-- tables of every kind
local u = { 4, 2, 3, 1 }
table.sort(u, function(a, b) return a > b end)
print("sort", table.concat(u, " "), table.unpack({ "a", "b", "c" }, 2))
local m = { x = 1, y = 2 }
setmetatable(m, { __add = function(a, b) return setmetatable({ x = a.x + b.x, y = a.y + b.y }, getmetatable(a)) end,
                   __tostring = function(v) return "(" .. v.x .. "," .. v.y .. ")" end,
                   __index = function(_, k) return k .. "!" end })
print("meta", tostring(m + m), m.z, rawget(m, "z"))
local keys = {}
for k in pairs({ b = 1, a = 2 }) do keys[#keys + 1] = k end
table.sort(keys)
print("pairs", table.concat(keys, " "), next({}) == nil, select("#", table.unpack(u)))

-- coroutines and error handling
local co = coroutine.wrap(function(a)
    local b = coroutine.yield(a * 2)
    local c, d = coroutine.yield(b + 1, b + 2)
    return "done", c, d
end)
print("coroutine", co(21), co(9), co("x", "y"))
local ok1, err1 = pcall(function() error("boom", 0) end)
local ok2, err2 = pcall(function() error({ code = 7 }) end)
local ok3, err3 = pcall(function() local x = nil; return x.field end)
print("error", ok1, err1, ok2, err2.code, ok3, err3:match(":%d+: (.*)") or err3)
print("xpcall", select(2, xpcall(function() error("handled") end, function(e) return "H:" .. e end)))

-- a sort of an algorithm: the sieve, and eight queens
local function sieve(n)
    local p, count = {}, 0
    for i = 2, n do
        if not p[i] then
            count = count + 1
            for j = i * i, n, i do p[j] = true end
        end
    end
    return count
end
local function queens(n)
    local col, sol = {}, 0
    local function place(r)
        if r > n then sol = sol + 1 return end
        for c = 1, n do
            local ok = true
            for i = 1, r - 1 do
                if col[i] == c or math.abs(col[i] - c) == r - i then ok = false break end
            end
            if ok then col[r] = c place(r + 1) end
        end
    end
    place(1)
    return sol
end
print("sieve", sieve(1000), queens(8), queens(6))

-- os and io
local f = assert(io.open("/tmp/lua-io.txt", "w"))
f:write("alpha", 1.5, "\n", "beta\n")
f:close()
local lines = {}
for line in io.lines("/tmp/lua-io.txt") do lines[#lines + 1] = line end
print("io", table.concat(lines, "|"), io.open("/no/such/file") == nil, select(2, io.open("/no/such/file")) ~= nil)
print("os", os.getenv("HOME") ~= nil, os.getenv("MALIX_UNSET_VARIABLE") == nil, os.date("!%Y-%m-%dT%H:%M:%S", 1000000000), os.date("!%B %e", 0), type(os.clock()), type(os.time()))
print("typeof", type(print), type(nil), type(io), type(coroutine.create(function() end)))
print("version", _VERSION, arg[0] and "script", ("%d items and %s"):format(2, "done"))

-- more of the libraries: a module found on the path, code loaded from a string,
-- the UTF-8 iterator, the random generator from a seed, and the files' names
local f = assert(io.open("/tmp/counter.lua", "w"))
f:write("local M = {}\nsetmetatable(M, { __call = function(_, n) return n * 2 end })\nfunction M.triple(n) return n * 3 end\nreturn M\n")
f:close()
package.path = "/tmp/?.lua;" .. package.path
local counter = require("counter")
print("require", counter(21), counter.triple(14), package.loaded.counter == counter)
local chunk, err = load("local x = ... return x + #'abc'", "=chunk")
print("load", chunk(40), select(2, load("return +")):match(":%d+: (.*)"), type(err))
local names = {}
for p, c in utf8.codes("aé€😀") do names[#names + 1] = p .. ":" .. utf8.char(c) end
print("utf8codes", table.concat(names, " "), utf8.len("aé€😀"), utf8.offset("aé€😀", -1) == 6)
math.randomseed(42)
local r = {}
for i = 1, 4 do r[#r + 1] = math.random(100) end
math.randomseed(42)
local again = math.random(100)
print("random", table.concat(r, ","), r[1] == again, math.random(5, 7) >= 5, type(math.random()))
local packed = string.pack("<i2 i4 i8 f d s1 z B", -2, -4, -8, 0.5, 2.25, "hi", "yo", 200)
local a, b, c, d, e, g, h, k = string.unpack("<i2 i4 i8 f d s1 z B", packed)
print("unpack", a, b, c, d, e, g, h, k, #packed, string.packsize("!<i4i8d"))
local t1 = { 1, 2, 3, 4, 5 }
table.move(t1, 1, 3, 4)
print("move", table.concat(t1, " "))
os.rename("/tmp/counter.lua", "/tmp/renamed.lua")
print("rename", io.open("/tmp/counter.lua") == nil, io.open("/tmp/renamed.lua") ~= nil, os.remove("/tmp/renamed.lua"), (os.remove("/tmp/renamed.lua")))
local n = 0
for _ in pairs(io) do n = n + 1 end
print("io functions", n >= 10, io.type(io.stdout), io.type(42))
local s2 = ("x"):rep(1000)
print("long", #s2, s2 == string.rep("x", 1000), #s2:gsub("x", "yy"))
