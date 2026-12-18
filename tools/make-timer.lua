#!/usr/bin/env lua
-- make-timer.lua: Track Make stage progress and script execution time.
--
-- Usage:
--   lua tools/make-timer.lua session <label> <cmd...>
--   lua tools/make-timer.lua run <stage> <cmd...>
--   lua tools/make-timer.lua wait <cmd...>
--
-- Follows the Tamlinux Make script standard (arch/make-standard.md) and
-- Lua module standard (arch/lua-modules.md). Measures script run time
-- only, excluding human approval and interactive wait time.

local home = os.getenv("HOME")
if home and home ~= "" then
    package.cpath = package.cpath .. ";" .. home .. "/.local/lib/lua/5.5/?.so"
end

local bit = require("bit")
local ffi = require("ffi")

ffi.cdef[[
typedef int pid_t;
struct timespec {
    long tv_sec;
    long tv_nsec;
};
int clock_gettime(int clk_id, struct timespec *tp);
pid_t fork(void);
pid_t getpid(void);
int execvp(const char *file, char *const argv[]);
pid_t waitpid(pid_t pid, int *wstatus, int options);
void _exit(int status);
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
int open(const char *pathname, int flags, unsigned int mode);
long write(int fd, const void *buf, size_t count);
int close(int fd);
int unlink(const char *pathname);
]]

local C = ffi.C
local CLOCK_MONOTONIC = 1
local O_WRONLY = 1
local O_CREAT = 64
local O_APPEND = 1024
local MODE_0600 = 384
local EINTR = 4

local ENV_TIMING_FILE = "TAM_MAKE_TIMING_FILE"
local ENV_WAIT_FILE = "TAM_MAKE_STAGE_WAIT_FILE"
local TABLE_WIDTH = 76

local function monotonic()
    local ts = ffi.new("struct timespec")
    if C.clock_gettime(CLOCK_MONOTONIC, ts) ~= 0 then
        return os.clock()
    end
    return tonumber(ts.tv_sec) + tonumber(ts.tv_nsec) * 1e-9
end

local function timing_enabled()
    return os.getenv("TIMING") ~= "0"
end

local function sanitize_field(s)
    return (tostring(s):gsub("[\t\r\n]+", " "))
end

local function append_line(path, line)
    local flags = bit.bor(O_WRONLY, O_CREAT, O_APPEND)
    local fd = C.open(path, flags, MODE_0600)
    if fd < 0 then
        return false
    end
    local total = #line
    local offset = 0
    local ptr = ffi.cast("const char *", line)
    while offset < total do
        local n = tonumber(C.write(fd, ptr + offset, total - offset))
        if n < 0 then
            if ffi.errno() ~= EINTR then
                C.close(fd)
                return false
            end
        elseif n == 0 then
            break
        else
            offset = offset + n
        end
    end
    C.close(fd)
    return offset == total
end

local function exec_cmd(cmd, child_env)
    io.stdout:flush()
    io.stderr:flush()

    local pid = C.fork()
    if pid < 0 then
        io.stderr:write("make-timer.lua: fork failed\n")
        return 1
    end

    if pid == 0 then
        if child_env then
            for k, v in pairs(child_env) do
                if v == false then
                    C.unsetenv(k)
                else
                    C.setenv(k, v, 1)
                end
            end
        end
        local argv = ffi.new("char *[?]", #cmd + 1)
        for i = 1, #cmd do
            argv[i - 1] = ffi.cast("char *", cmd[i])
        end
        argv[#cmd] = nil
        C.execvp(cmd[1], argv)
        local msg = string.format("make-timer.lua: failed to exec '%s'\n", cmd[1])
        C.write(2, msg, #msg)
        C._exit(127)
    end

    local wstatus = ffi.new("int[1]")
    while true do
        local r = C.waitpid(pid, wstatus, 0)
        if r >= 0 then
            break
        end
        if ffi.errno() ~= EINTR then
            return 1
        end
    end

    local status = wstatus[0]
    local sig = bit.band(status, 0x7f)
    if sig == 0 then
        return bit.band(bit.rshift(status, 8), 0xff)
    end
    return 128 + sig
end

local function merge_intervals(intervals)
    if #intervals == 0 then
        return {}
    end
    table.sort(intervals, function(a, b)
        if a[1] == b[1] then
            return a[2] < b[2]
        end
        return a[1] < b[1]
    end)
    local merged = { { intervals[1][1], intervals[1][2] } }
    for i = 2, #intervals do
        local cur = intervals[i]
        local last = merged[#merged]
        if cur[1] <= last[2] then
            if cur[2] > last[2] then
                last[2] = cur[2]
            end
        else
            merged[#merged + 1] = { cur[1], cur[2] }
        end
    end
    return merged
end

local function subtract_waits(t0, t1, waits)
    if t1 <= t0 then
        return {}
    end
    local clipped = {}
    for i = 1, #waits do
        local ws = math.max(t0, waits[i][1])
        local we = math.min(t1, waits[i][2])
        if we > ws then
            clipped[#clipped + 1] = { ws, we }
        end
    end
    local merged = merge_intervals(clipped)
    local active = {}
    local cursor = t0
    for i = 1, #merged do
        local ws, we = merged[i][1], merged[i][2]
        if ws > cursor then
            active[#active + 1] = { cursor, ws }
        end
        if we > cursor then
            cursor = we
        end
    end
    if t1 > cursor then
        active[#active + 1] = { cursor, t1 }
    end
    return active
end

local function sum_intervals(intervals)
    local total = 0.0
    for i = 1, #intervals do
        total = total + (intervals[i][2] - intervals[i][1])
    end
    return total
end

local function read_wait_file(path)
    local waits = {}
    local f = io.open(path, "r")
    if not f then
        return waits
    end
    for line in f:lines() do
        local s_str, e_str = line:match("^([^\t]+)\t([^\t]+)$")
        local s, e = tonumber(s_str), tonumber(e_str)
        if s and e and e > s then
            waits[#waits + 1] = { s, e }
        end
    end
    f:close()
    C.unlink(path)
    return waits
end

local function encode_intervals(intervals)
    local parts = {}
    for i = 1, #intervals do
        parts[i] = string.format("%.6f:%.6f", intervals[i][1], intervals[i][2])
    end
    return table.concat(parts, ",")
end

local function decode_intervals(text, out)
    if not text or text == "" then
        return
    end
    for pair in text:gmatch("[^,]+") do
        local s_str, e_str = pair:match("^([^:]+):([^:]+)$")
        local s, e = tonumber(s_str), tonumber(e_str)
        if s and e and e > s then
            out[#out + 1] = { s, e }
        end
    end
end

local function print_summary(ledger_path, label)
    local f = io.open(ledger_path, "r")
    if not f then
        return
    end

    local rows = {}
    local all_intervals = {}
    local stage_sum = 0.0
    for line in f:lines() do
        local stage, sec_str, code_str, iv_str =
            line:match("^([^\t]+)\t([^\t]+)\t([^\t]+)\t?(.*)$")
        local sec = tonumber(sec_str)
        local code = tonumber(code_str) or 0
        if stage and sec then
            local display = stage
            if code ~= 0 then
                display = string.format("%s [FAILED (%d)]", stage, code)
            end
            rows[#rows + 1] = { display = display, sec = sec }
            stage_sum = stage_sum + sec
            decode_intervals(iv_str, all_intervals)
        end
    end
    f:close()

    if #rows == 0 then
        return
    end

    local merged = merge_intervals(all_intervals)
    local active_time = #merged > 0 and sum_intervals(merged) or stage_sum

    local label_width = TABLE_WIDTH - 12
    for i = 1, #rows do
        if #rows[i].display > label_width then
            label_width = #rows[i].display
        end
    end
    local width = math.max(TABLE_WIDTH, label_width + 12)
    local bar = string.rep("=", width)
    local dash = string.rep("-", width)
    local title = label and label ~= ""
        and ("Make Timing Summary (" .. label .. ")")
        or "Make Timing Summary"

    io.stdout:write("\n" .. bar .. "\n")
    io.stdout:write(title .. "\n")
    io.stdout:write(bar .. "\n")
    for i = 1, #rows do
        io.stdout:write(string.format(
            "  %-" .. label_width .. "s  %7.2fs\n",
            rows[i].display,
            rows[i].sec
        ))
    end
    io.stdout:write(dash .. "\n")
    if math.abs(stage_sum - active_time) >= 0.015 then
        io.stdout:write(string.format(
            "  %-" .. label_width .. "s  %7.2fs\n",
            "Stage sum",
            stage_sum
        ))
        io.stdout:write(string.format(
            "  %-" .. label_width .. "s  %7.2fs\n",
            "Active script time",
            active_time
        ))
    else
        io.stdout:write(string.format(
            "  %-" .. label_width .. "s  %7.2fs\n",
            "Total script time",
            active_time
        ))
    end
    io.stdout:write(bar .. "\n\n")
    io.stdout:flush()
end

local function make_temp_path(prefix)
    local tmpdir = os.getenv("TMPDIR") or "/tmp"
    local pid = tonumber(C.getpid())
    local stamp = math.floor(monotonic() * 1e6)
    return string.format("%s/%s-%d-%d.tsv", tmpdir, prefix, pid, stamp)
end

local function cmd_session(label, cmd)
    if not timing_enabled() or os.getenv(ENV_TIMING_FILE) then
        return exec_cmd(cmd)
    end
    local ledger_path = make_temp_path("tam-make-timings")
    local code = exec_cmd(cmd, { [ENV_TIMING_FILE] = ledger_path })
    print_summary(ledger_path, label)
    C.unlink(ledger_path)
    return code
end

local function cmd_run(stage, cmd)
    local timed = timing_enabled()
    io.stdout:write(string.format("==> [start] %s\n", stage))
    io.stdout:flush()

    local wait_path = nil
    local child_env = nil
    if timed then
        wait_path = make_temp_path("tam-make-wait")
        child_env = { [ENV_WAIT_FILE] = wait_path }
    end

    local t0 = timed and monotonic() or 0
    local code = exec_cmd(cmd, child_env)
    local t1 = timed and monotonic() or 0

    local status = code == 0 and "done" or string.format("failed (%d)", code)
    if timed then
        local waits = wait_path and read_wait_file(wait_path) or {}
        local active = subtract_waits(t0, t1, waits)
        local dt = sum_intervals(active)
        local pad = code == 0 and "  " or " "
        io.stdout:write(string.format(
            "==> [%s]%s%s (%.2fs)\n",
            status, pad, stage, dt
        ))
        io.stdout:flush()

        local ledger = os.getenv(ENV_TIMING_FILE)
        if ledger and ledger ~= "" then
            local row = string.format(
                "%s\t%.6f\t%d\t%s\n",
                sanitize_field(stage),
                dt,
                code,
                encode_intervals(active)
            )
            append_line(ledger, row)
        end
    else
        local pad = code == 0 and "  " or " "
        io.stdout:write(string.format("==> [%s]%s%s\n", status, pad, stage))
        io.stdout:flush()
    end

    return code
end

local function cmd_wait(cmd)
    local t0 = monotonic()
    local code = exec_cmd(cmd)
    local t1 = monotonic()
    local wait_path = os.getenv(ENV_WAIT_FILE)
    if wait_path and wait_path ~= "" and t1 > t0 then
        append_line(wait_path, string.format("%.6f\t%.6f\n", t0, t1))
    end
    return code
end

local function slice(t, first)
    local out = {}
    for i = first, #t do
        out[#out + 1] = t[i]
    end
    return out
end

local function usage()
    io.stderr:write(
        "usage: make-timer.lua session <label> <cmd...>\n" ..
        "       make-timer.lua run <stage> <cmd...>\n" ..
        "       make-timer.lua wait <cmd...>\n"
    )
    return 2
end

local function main(args)
    local action = args[1]
    if action == "session" then
        if #args < 3 then return usage() end
        return cmd_session(args[2], slice(args, 3))
    elseif action == "run" then
        if #args < 3 then return usage() end
        return cmd_run(args[2], slice(args, 3))
    elseif action == "wait" then
        if #args < 2 then return usage() end
        return cmd_wait(slice(args, 2))
    end
    return usage()
end

os.exit(main(arg))
