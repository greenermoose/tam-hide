#!/usr/bin/env lua
-- make-timer.lua: Track Make stage progress and script execution time.
--
-- Usage:
--   lua tools/make-timer.lua session <label> <cmd...>
--   lua tools/make-timer.lua run <stage> <cmd...>
--   lua tools/make-timer.lua each <stage> <shell command>...
--   lua tools/make-timer.lua wait <cmd...>
--
-- "each" runs independent shell commands side by side, one per CPU (JOBS
-- sets another number). It prints a command's output when that command ends,
-- finishes them all, and fails if any failed.
--
-- Follows the Tamlinux Make script standard (arch/make-standard.md) and
-- Lua module standard (arch/lua-modules.md). Measures script run time
-- only, excluding human approval and interactive wait time.
--
-- Test and check sessions are watched. Twice a second the watch reads the
-- CPU time and state of every process under the stage. When none of them has
-- run for STALL_NOTICE seconds it names them and what each one waits in;
-- after STALL_LIMIT seconds it stops them and the stage fails with 124. A
-- stage that keeps running past STAGE_LIMIT seconds is stopped the same way.
-- TAM_MAKE_WATCH=0 turns the watch off, for a debugger. The other limits
-- are TAM_STALL_LIMIT and TAM_STAGE_LIMIT, in seconds.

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
int dup2(int fd, int target);
int prctl(int option, unsigned long a, unsigned long b, unsigned long c, unsigned long d);
int unlink(const char *pathname);
int kill(pid_t pid, int sig);
long syscall(long number, ...);
struct tam_timer_pollfd { int fd; short events; short revents; };
int tam_timer_poll(struct tam_timer_pollfd *fds, unsigned long count,
                   int timeout) __asm__("poll");
struct tam_timer_dirent {
    unsigned long ino;
    long off;
    unsigned short reclen;
    unsigned char type;
    char name[256];
};
void *opendir(const char *path);
struct tam_timer_dirent *tam_timer_readdir(void *dir) __asm__("readdir");
int closedir(void *dir);
]]

local C = ffi.C
local CLOCK_MONOTONIC = 1
local O_WRONLY = 1
local O_CREAT = 64
local O_APPEND = 1024
local MODE_0600 = 384
local PR_SET_NO_NEW_PRIVS = 38
local EINTR = 4

local ENV_TIMING_FILE = "TAM_MAKE_TIMING_FILE"
local ENV_WAIT_FILE = "TAM_MAKE_STAGE_WAIT_FILE"
local ENV_WATCH = "TAM_MAKE_WATCH"
local TABLE_WIDTH = 76

local SYS_PIDFD_OPEN = 434
local TICK_MS = 500
local CPU_HZ = 100
-- A tree that only polls still uses a little CPU; below this share of one
-- core it is waiting, not working.
local BUSY_SHARE = 0.03
local STALL_NOTICE = 2
local STALL_LIMIT = tonumber(os.getenv("TAM_STALL_LIMIT")) or 5
local no_new_privs = false
local STAGE_LIMIT = tonumber(os.getenv("TAM_STAGE_LIMIT")) or 300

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

local function read_file(path)
    local f = io.open(path, "rb")
    if not f then
        return nil
    end
    local data = f:read("a")
    f:close()
    return data
end

local function thread_ids(pid)
    local ids = {}
    local dir = C.opendir("/proc/" .. pid .. "/task")
    if dir == nil then
        return ids
    end
    while true do
        local entry = C.tam_timer_readdir(dir)
        if entry == nil then
            break
        end
        local name = ffi.string(entry.name)
        if name:match("^%d+$") then
            ids[#ids + 1] = name
        end
    end
    C.closedir(dir)
    return ids
end

-- Every process under pid: total CPU ticks (exited children included), and
-- whether any thread is running, runnable or in disk I/O right now.
local function sample_tree(pid)
    local tree = { ticks = 0, active = false, procs = {} }
    local function visit(id, depth)
        local stat = read_file("/proc/" .. id .. "/stat")
        local rest = stat and stat:match("^.*%) (.*)$")
        if not rest then
            return
        end
        local field = {}
        for word in rest:gmatch("%S+") do
            field[#field + 1] = word
        end
        for i = 12, 15 do
            tree.ticks = tree.ticks + (tonumber(field[i]) or 0)
        end
        tree.procs[#tree.procs + 1] = { pid = id, depth = depth, state = field[1] }
        for _, tid in ipairs(thread_ids(id)) do
            local base = "/proc/" .. id .. "/task/" .. tid
            local state = (read_file(base .. "/stat") or ""):match("^.*%) (%a)")
            if state == "R" or state == "D" then
                tree.active = true
            end
            for child in (read_file(base .. "/children") or ""):gmatch("%d+") do
                visit(child, depth + 1)
            end
        end
    end
    visit(tostring(pid), 0)
    return tree
end

local function describe_tree(tree)
    for _, p in ipairs(tree.procs) do
        local args = (read_file("/proc/" .. p.pid .. "/cmdline") or "")
            :gsub("%z+$", ""):gsub("[%z%c]+", " ")
        local wchan = read_file("/proc/" .. p.pid .. "/wchan") or ""
        if wchan == "" or wchan == "0" then
            wchan = "-"
        end
        io.stdout:write(("      %s%s %s %s  %s\n"):format(
            ("  "):rep(p.depth), p.pid, p.state, wchan, args:sub(1, 160)))
    end
    io.stdout:flush()
end

local function stop_tree(pid)
    -- Ask first so that traps can clean up, then insist.
    local tree = sample_tree(pid)
    for _, p in ipairs(tree.procs) do
        C.kill(tonumber(p.pid), 15)
    end
    return tree
end

local function kill_tree(pid, stopped)
    for _, tree in ipairs({ stopped, sample_tree(pid) }) do
        for _, p in ipairs(tree.procs) do
            C.kill(tonumber(p.pid), 9)
        end
    end
end

-- One child process and what the watch knows about its tree.
local function new_child(pid, name, watched)
    local now = monotonic()
    return {
        pid = pid, name = name, watched = watched, start = now,
        pidfd = tonumber(C.syscall(SYS_PIDFD_OPEN, ffi.cast("int", pid), ffi.cast("int", 0))),
        last = now, last_ticks = 0, quiet = 0, idle = 0, noticed = false, stopped = false,
    }
end

-- Look at one running child; name it if it went quiet, stop it if it hung.
local function check_child(child)
    if child.stopped then
        if not child.killed and monotonic() - child.stopped >= 1 then
            child.killed = true
            kill_tree(child.pid, child.asked)
        end
        return
    end
    local now = monotonic()
    local tree = sample_tree(child.pid)
    local share = (tree.ticks - child.last_ticks) / CPU_HZ / math.max(now - child.last, 0.01)
    if tree.active or share > BUSY_SHARE then
        child.quiet, child.noticed = 0, false
    else
        child.quiet = child.quiet + (now - child.last)
        child.idle = child.idle + (now - child.last)
    end
    child.last, child.last_ticks = now, tree.ticks
    local reason
    if child.quiet >= STALL_LIMIT then
        reason = ("nothing has run for %.0fs"):format(child.quiet)
    elseif now - child.start >= STAGE_LIMIT then
        reason = ("still running after %.0fs"):format(now - child.start)
    end
    if reason then
        io.stdout:write(("==> [stalled] %s: %s; stopping it\n"):format(child.name, reason))
        describe_tree(tree)
        child.stopped, child.asked = now, stop_tree(child.pid)
    elseif child.quiet >= STALL_NOTICE and not child.noticed then
        child.noticed = true
        io.stdout:write(("==> [quiet] %s: nothing has run for %.0fs\n"):format(child.name, child.quiet))
        describe_tree(tree)
    end
end

-- Exit status of a child that has ended, or of one the kernel cannot watch.
local function reap(child)
    if child.pidfd >= 0 then
        C.close(child.pidfd)
    end
    local wstatus = ffi.new("int[1]")
    while C.waitpid(child.pid, wstatus, 0) < 0 do
        if ffi.errno() ~= EINTR then
            return 1
        end
    end
    if child.stopped then
        return 124
    end
    local sig = bit.band(wstatus[0], 0x7f)
    if sig == 0 then
        return bit.band(bit.rshift(wstatus[0], 8), 0xff)
    end
    return 128 + sig
end

-- Block until one of the children ends, checking the others meanwhile.
-- Returns its index.
local function wait_any(children)
    local fds = ffi.new("struct tam_timer_pollfd[?]", #children)
    local watched = false
    for i, child in ipairs(children) do
        if child.pidfd < 0 then
            return i
        end
        fds[i - 1].fd, fds[i - 1].events = child.pidfd, 1
        watched = watched or child.watched
    end
    while true do
        local ready = C.tam_timer_poll(fds, #children, watched and TICK_MS or -1)
        for i = 1, #children do
            if ready > 0 and fds[i - 1].revents ~= 0 then
                return i
            end
        end
        for _, child in ipairs(children) do
            if child.watched and monotonic() - child.last >= TICK_MS / 2000 then
                check_child(child)
            end
        end
    end
end

local function start_cmd(cmd, child_env, output)
    io.stdout:flush()
    io.stderr:flush()

    local pid = C.fork()
    if pid ~= 0 then
        return pid
    end
    -- pkexec and sudo cannot give a test root, whatever the test runs.
    if no_new_privs then
        C.prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)
    end
    if output then
        C.dup2(output, 1)
        C.dup2(output, 2)
        C.close(output)
    end
    for k, v in pairs(child_env or {}) do
        if v == false then
            C.unsetenv(k)
        else
            C.setenv(k, v, 1)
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

local function exec_cmd(cmd, child_env, watch_stage)
    local pid = start_cmd(cmd, child_env)
    if pid < 0 then
        io.stderr:write("make-timer.lua: fork failed\n")
        return 1, 0
    end
    local child = new_child(pid, watch_stage, watch_stage ~= nil)
    if watch_stage then
        wait_any({ child })
    end
    return reap(child), child.idle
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

-- Only test sessions are watched. An install may wait for a person.
local function is_test_label(label)
    local target = label:match(":%s*(%S+)") or label
    for word in target:gmatch("%a+") do
        if word == "test" or word == "tests" or word == "check" or word == "sanitize" then
            return true
        end
    end
    return false
end

local function cmd_session(label, cmd)
    local env = {}
    if is_test_label(label) then
        no_new_privs = true
        if not os.getenv(ENV_WATCH) then
            env[ENV_WATCH] = "1"
        end
    end
    if not timing_enabled() or os.getenv(ENV_TIMING_FILE) then
        return (exec_cmd(cmd, env))
    end
    local ledger_path = make_temp_path("tam-make-timings")
    env[ENV_TIMING_FILE] = ledger_path
    local code = exec_cmd(cmd, env)
    print_summary(ledger_path, label)
    C.unlink(ledger_path)
    return code
end

-- Print the lines around a stage, time it, and record it in the ledger.
-- body(child_env, watched) returns the exit status and the seconds spent
-- waiting.
local function run_stage(stage, body)
    local timed = timing_enabled()
    io.stdout:write(string.format("==> [start] %s\n", stage))
    io.stdout:flush()

    local wait_path = nil
    local child_env = {}
    if timed then
        wait_path = make_temp_path("tam-make-wait")
        child_env[ENV_WAIT_FILE] = wait_path
    end
    -- The outermost stage watches everything below it.
    local watch = os.getenv(ENV_WATCH)
    if watch == "1" then
        child_env[ENV_WATCH] = "nested"
    end

    local t0 = timed and monotonic() or 0
    local code, idle = body(child_env, watch)
    local t1 = timed and monotonic() or 0

    local status = code == 0 and "done" or string.format("failed (%d)", code)
    if timed then
        local waits = wait_path and read_wait_file(wait_path) or {}
        local active = subtract_waits(t0, t1, waits)
        local dt = sum_intervals(active)
        local pad = code == 0 and "  " or " "
        io.stdout:write(string.format(
            "==> [%s]%s%s (%.2fs%s)\n",
            status, pad, stage, dt,
            idle >= 1 and (", %.1fs waiting"):format(idle) or ""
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

local function cmd_run(stage, cmd)
    return run_stage(stage, function(child_env, watch)
        return exec_cmd(cmd, child_env, watch == "1" and stage or nil)
    end)
end

local function job_count()
    local jobs = tonumber(os.getenv("JOBS"))
    if not jobs then
        local p = io.popen("nproc 2>/dev/null")
        jobs = p and tonumber(p:read("l"))
        if p then
            p:close()
        end
    end
    return math.max(1, math.floor(jobs or 1))
end

local function cmd_each(stage, commands)
    return run_stage(stage, function(child_env, watch)
        -- Watched one by one, so a report names the command that hung.
        local watched = watch == "1" or watch == "nested"
        if watched then
            child_env[ENV_WATCH] = "nested"
        end
        local jobs, running, next_command, failed = job_count(), {}, 1, 0
        local function launch(command)
            local path = make_temp_path("tam-make-each-" .. next_command)
            local fd = C.open(path, bit.bor(O_WRONLY, O_CREAT, O_APPEND), MODE_0600)
            local pid = fd >= 0 and start_cmd({ "/bin/sh", "-c", command }, child_env, fd) or -1
            if fd >= 0 then
                C.close(fd)
            end
            if pid < 0 then
                C.unlink(path)
                io.stderr:write("make-timer.lua: cannot start: " .. command .. "\n")
                failed = failed + 1
                return
            end
            local child = new_child(pid, command, watched)
            child.output = path
            running[#running + 1] = child
        end
        while next_command <= #commands or #running > 0 do
            while next_command <= #commands and #running < jobs do
                launch(commands[next_command])
                next_command = next_command + 1
            end
            if #running > 0 then
                local child = table.remove(running, wait_any(running))
                local code = reap(child)
                io.stdout:write(read_file(child.output) or "")
                C.unlink(child.output)
                io.stdout:write(("    %s %s (%.2fs%s)\n"):format(
                    code == 0 and "ok    " or ("FAILED (%d)"):format(code),
                    child.name, monotonic() - child.start,
                    child.idle >= 1 and (", %.1fs waiting"):format(child.idle) or ""))
                io.stdout:flush()
                if code ~= 0 then
                    failed = failed + 1
                end
            end
        end
        return failed == 0 and 0 or 1, 0
    end)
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
        "       make-timer.lua each <stage> <shell command>...\n" ..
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
    elseif action == "each" then
        if #args < 3 then return usage() end
        return cmd_each(args[2], slice(args, 3))
    elseif action == "wait" then
        if #args < 2 then return usage() end
        return cmd_wait(slice(args, 2))
    end
    return usage()
end

os.exit(main(arg))
