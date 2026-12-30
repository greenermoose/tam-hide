-- SPDX-License-Identifier: GPL-3.0-or-later
-- Lock and unlock a whole computer in a virtual machine of each rootstock:
-- its own kernel, init, login manager, PAM and tam-pane, with tam-hide built
-- there from this checkout. Users and passwords are made up. Nothing is
-- fetched, and this computer's logins are never touched.
--
--   lua tests/vm.lua prepare alpine|arch|gentoo|void
--   lua tests/vm.lua run     alpine|arch|gentoo|void
--   lua tests/vm.lua all     ROOTSTOCK...
--
-- "all" runs two at a time, for memory, and prepares those not there yet.
-- After a failure it also runs $TAM_HIDE_ASK, a shell command, in the machine.
--
-- "prepare" unpacks a saved installed system once; "run" builds this checkout
-- in it and does the checks. TAM_HIDE_IMAGES holds ROOTSTOCK/root.tar.zst and
-- ROOTSTOCK/boot.tar, as "tam grow image build" leaves them. TAM_HIDE_VM is
-- where the disks go (about 3 GB each); pictures and logs are left there too.
--
-- tam-pane does not draw without a graphics card, so QEMU needs its
-- virtio-gpu-gl-pci device and egl-headless display. If they are not
-- installed, TAM_HIDE_QEMU_GPU names a folder with Arch's packages of them
-- (qemu-hw-display-virtio-gpu*, qemu-ui-egl-headless, qemu-ui-opengl and
-- virglrenderer) unpacked.

local ACTION, STOCK = arg[1], arg[2]
local INIT = { alpine = "openrc", arch = "systemd", gentoo = "openrc",
    void = "runit" }

if ACTION == "all" then
    local runs, good = {}, #arg > 1
    local function finish()
        local all_good = true
        for _, one in ipairs(runs) do
            for line in one:lines() do
                print(line)
                io.stdout:flush()
            end
            all_good = one:close() and all_good
        end
        runs = {}
        return all_good
    end
    for i = 2, #arg do
        assert(INIT[arg[i]], "no such rootstock: " .. arg[i])
        if #runs == 2 then
            good = finish() and good
        end
        local disk = (os.getenv("TAM_HIDE_VM") or "build/vm") .. "/" ..
            arg[i] .. "/disk.img"
        local me = "'" .. arg[-1] .. "' tests/vm.lua "
        runs[#runs + 1] = io.popen("{ test -e '" .. disk .. "' || " .. me ..
            "prepare " .. arg[i] .. "; } 2>&1 && " .. me .. "run " ..
            arg[i] .. " 2>&1")
    end
    good = finish() and good
    os.exit(good and true or false)
end

assert((ACTION == "prepare" or ACTION == "run") and INIT[STOCK],
    "usage: lua tests/vm.lua prepare|run alpine|arch|gentoo|void")
local IMAGE = (os.getenv("TAM_HIDE_IMAGES") or
    "/data/scratch/row39f/out") .. "/" .. STOCK
local DIR = (os.getenv("TAM_HIDE_VM") or "build/vm") .. "/" .. STOCK
local ROOT = DIR .. "/root"

local function sh(command)
    assert(os.execute(command), "failed: " .. command)
end

local function capture(command)
    local pipe = assert(io.popen(command))
    local text = pipe:read("a")
    assert(pipe:close(), "failed: " .. command)
    return (text:gsub("%s+$", ""))
end

local function read(path)
    local file = assert(io.open(path, "rb"))
    local text = file:read("a")
    file:close()
    return text
end

local function write(path, text)
    sh("mkdir -p '" .. path:match("^(.*)/") .. "'")
    local file = assert(io.open(path, "w"))
    assert(file:write(text))
    file:close()
end

-- The machine's disk ------------------------------------------------------

-- Left out to save room; the checks use none of it.
local SKIP = { "./dev/*", "./boot/*", "*/firmware/*", "./usr/lib/chromium*",
    "./opt/tamlinux*", "./usr/share/doc/*", "./usr/share/man/*",
    "./usr/share/locale/*", "./usr/share/gir-1.0/*", "./usr/share/sgml/*",
    "./usr/share/ibus/*", "./usr/lib/guile*", "./var/db/repos/*",
    "*/kernel/sound/*", "*/kernel/drivers/net/*", "*/kernel/drivers/media/*" }

local function prepare()
    sh("rm -rf '" .. DIR .. "' && mkdir -p '" .. ROOT .. "'")
    local skip = {}
    for _, pattern in ipairs(SKIP) do
        skip[#skip + 1] = "--exclude='" .. pattern .. "'"
    end
    -- One fakeroot for both, so that owners and set-user-ID bits reach the
    -- disk.
    write(DIR .. "/make-disk", table.concat({
        "set -eu",
        "zstd -dc '" .. IMAGE .. "/root.tar.zst' | tar -xf - -C '" .. ROOT ..
            "' --wildcards " .. table.concat(skip, " "),
        "mkdir -p '" .. ROOT .. "/dev'",
        "truncate -s 8G '" .. DIR .. "/disk.img'",
        "mke2fs -q -t ext4 -d '" .. ROOT .. "' '" .. DIR .. "/disk.img'",
    }, "\n") .. "\n")
    sh("fakeroot sh '" .. DIR .. "/make-disk'")
    sh("mkdir '" .. DIR .. "/boot' && tar -xf '" .. IMAGE ..
        "/boot.tar' -C '" .. DIR .. "/boot'")
end

-- A small first disk: the static init and what it needs to find /dev/vda.
local function build_initrd()
    local tree = DIR .. "/initrd.d"
    sh("rm -rf '" .. tree .. "' && mkdir -p '" .. tree .. "/modules' '" ..
        tree .. "/dev' '" .. tree .. "/new'")
    sh("cc -O1 -static -o '" .. tree .. "/init' tests/vm/init.c")
    local version = capture("ls '" .. ROOT .. "/lib/modules/' | head -n 1")
    local order, seen = {}, {}
    for _, module in ipairs({ "virtio_pci", "virtio_blk", "ext4" }) do
        local list = capture("modprobe -d '" .. ROOT .. "' -S " .. version ..
            " --show-depends " .. module)
        for path in list:gmatch("insmod (%S+)") do
            if not seen[path] then
                seen[path] = true
                local name = path:match("([^/]+%.ko)[^/]*$")
                local unpack = path:match("%.zst$") and "zstd -dc" or
                    path:match("%.gz$") and "gzip -dc" or
                    path:match("%.xz$") and "xz -dc" or "cat"
                sh(unpack .. " '" .. path .. "' > '" .. tree .. "/modules/" ..
                    name .. "'")
                order[#order + 1] = "/modules/" .. name
            end
        end
    end
    write(tree .. "/modules/order", table.concat(order, "\n") .. "\n")
    sh("cd '" .. tree .. "' && find . | cpio -o -H newc -R 0:0 --quiet " ..
        "> ../initrd")
    -- The kernel is beside the module tree or in the boot files.
    return capture("find '" .. DIR .. "/boot' '" .. ROOT ..
        "/lib/modules/" .. version .. "' -name 'vmlinuz*' -type f | head -n 1")
end

-- Build libtam and tam-hide in the unpacked system, as a user of it would.
local function build_programs()
    sh("rm -rf '" .. DIR .. "/src' && mkdir -p '" .. DIR .. "/src'")
    -- libtam as committed: someone may be working in its checkout.
    sh("git -C ../libtam archive --prefix=libtam/ HEAD | tar -xf - -C '" ..
        DIR .. "/src'")
    sh("mkdir '" .. DIR .. "/src/tam-hide' && cp -r Makefile VERSION src " ..
        "protocols tests tools '" .. DIR .. "/src/tam-hide/'")
    local log = DIR .. "/build.log"
    local built = os.execute("bwrap --unshare-all --uid 0 --gid 0 --bind '" ..
        ROOT .. "' / --dev /dev --proc /proc --tmpfs /tmp --bind '" .. DIR ..
        "/src' /tmp --clearenv --setenv HOME /tmp/home --setenv PATH " ..
        "/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin --setenv LANG C.UTF-8 " ..
        "--chdir /tmp sh -ec 'mkdir -p /tmp/home; " ..
        "lua=$(command -v lua5.5 || command -v lua); " ..
        "make -j4 -C libtam LUA=$lua MAKE_TIMER= PREFIX=/tmp/home/.local " ..
        "install-core install-keymap install-tui; " ..
        "make -j4 -C tam-hide LUA=$lua MAKE_TIMER= all test' > '" .. log .. "' 2>&1")
    if not built then
        error("the build failed:\n" .. capture("tail -n 30 '" .. log .. "'"))
    end
end

-- Files added to the system at start, from a second disk that is a tar file.
local PASSWORD = { alice = "wonder1", carol = "singer2" }
local PASSCODE = { alice = "rabbit33", carol = "carol456", bob = "nobody77" }

local function build_payload(at_boot)
    local tree = DIR .. "/payload"
    sh("rm -rf '" .. tree .. "' && mkdir -p '" .. tree .. "/usr/local/bin'")
    sh("install -m 755 '" .. DIR .. "/src/tam-hide/build/tam-hide' '" .. DIR ..
        "/src/tam-hide/build/tam-hided' '" .. DIR ..
        "/src/tam-hide/build/tam-hidectl' '" .. tree .. "/usr/local/bin/'")
    write(tree .. "/usr/local/bin/tam-hide-lock",
        "#!/bin/sh\n" ..
        "blank=$(cat /run/tam-hide-blank 2>/dev/null || echo 0)\n" ..
        "exec /usr/local/bin/tam-hide --blank-after \"$blank\"\n")
    sh("chmod 755 '" .. tree .. "/usr/local/bin/tam-hide-lock'")
    sh("cc -O1 -static -o '" .. tree .. "/usr/local/bin/as' tests/vm/as.c")
    sh("mkdir -p '" .. tree .. "/etc' '" .. tree .. "/srv'")
    sh("cp tests/vm/desktop.lua '" .. tree .. "/srv/desktop.lua'")
    if INIT[STOCK] == "systemd" then
        sh("install -Dm644 systemd/tam-hided.service '" .. tree ..
            "/etc/systemd/system/tam-hided.service'")
    elseif INIT[STOCK] == "openrc" then
        sh("install -Dm755 openrc/tam-hided '" .. tree ..
            "/etc/init.d/tam-hided'")
    else
        sh("install -Dm755 runit/tam-hided/run '" .. tree ..
            "/etc/sv/tam-hided/run'")
    end
    if at_boot == "idle" then
        for _, p in ipairs({
            tree .. "/etc/systemd/system/tam-hided.service",
            tree .. "/etc/init.d/tam-hided",
            tree .. "/etc/sv/tam-hided/run",
        }) do
            os.execute("test -f '" .. p .. "' && sed -i 's/--idle-lock 300/--idle-lock 3/' '" .. p .. "'")
        end
        -- Exercise real PrepareForSleep + delay inhibitor without hanging QEMU in S3.
        if INIT[STOCK] == "systemd" then
            write(tree .. "/etc/systemd/system/systemd-suspend.service",
                "[Unit]\nDescription=VM test suspend\n[Service]\nType=oneshot\nExecStart=/bin/true\n")
        else
            write(tree .. "/etc/elogind/sleep.conf.d/vm-test.conf",
                "[Sleep]\nAllowSuspend=yes\nSuspendState=freeze\n")
        end
    end
    -- Log a user in by name. /srv/type-USER says what the login manager is
    -- told about the session.
    for _, user in ipairs({ "alice", "carol" }) do
        write(tree .. "/usr/local/bin/login-" .. user, "#!/bin/sh\n" ..
            -- A person cannot log in before the login manager is up.
            -- Looking for its folder does not start it, as asking would.
            "until [ -d /run/systemd/sessions ]; do sleep 0.1; done\n" ..
            -- At boot nobody logs in until the check asks for it, once.
            (at_boot and "until rm /run/go-" .. user ..
            " 2>/dev/null; do sleep 0.1; done\n" or "") ..
            "XDG_SESSION_TYPE=$(cat /srv/type-" .. user ..
            " 2>/dev/null || echo tty)\nexport XDG_SESSION_TYPE\n" ..
            "exec " .. (STOCK == "alpine" and "/bin/login" or
            "/usr/bin/login") .. " -f " .. user .. "\n")
    end
    -- At boot, as real desktops are today: started from a text login.
    write(tree .. "/srv/type-alice", at_boot and "tty\n" or "wayland\n")
    -- Runs once on the disk before the system's init does.
    local setup = { "#!/bin/sh", "set -eu",
        "export PATH=/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin",
        ": > /etc/fstab", "rm -f /etc/crypttab" }
    for id, user in ipairs({ "alice", "carol" }) do
        local hash = capture("openssl passwd -6 " .. PASSWORD[user])
        local uid = 1000 + id
        for _, line in ipairs({
            "echo '" .. user .. ":x:" .. uid .. ":" .. uid .. "::/home/" ..
                user .. ":/bin/bash' >> /etc/passwd",
            "echo '" .. user .. ":x:" .. uid .. ":' >> /etc/group",
            "echo '" .. user .. ":" .. hash .. ":20000::::::' >> /etc/shadow",
            "mkdir -p /home/" .. user,
        }) do
            setup[#setup + 1] = line
        end
    end
    setup[#setup + 1] = [[
cat > /home/alice/.bash_profile <<'END'
export PATH=/usr/local/bin:/usr/lib/tamlinux/current/bin:/usr/bin:/bin
# A desktop is started from the VT that shows.
until grep -qx tty1 /sys/class/tty/tty0/active; do sleep 0.1; done
]] .. (at_boot and "" or "exec ") .. [[
tam-pane -c /srv/desktop.lua > /tmp/tam-pane.log 2>&1
END
echo "PS1='$ '" > /home/carol/.bash_profile
chown -R 1001:1001 /home/alice
chown -R 1002:1002 /home/carol
chmod 755 /usr/local/bin/login-*
]]
    local control = "stty -F /dev/ttyS0 -echo; exec sh -c 'echo READY; " ..
        "exec sh' < /dev/ttyS0 > /dev/ttyS0 2>&1"
    write(tree .. "/usr/local/bin/control", "#!/bin/sh\nexport PATH=" ..
        "/usr/local/bin:/usr/lib/tamlinux/current/bin:/usr/bin:/usr/sbin:" ..
        "/bin:/sbin PS1= TERM=dumb\n" .. control .. "\n")
    setup[#setup + 1] = "chmod 755 /usr/local/bin/control"
    if STOCK == "alpine" then
        setup[#setup + 1] = [[
rm -f /etc/runlevels/default/sshd /etc/runlevels/default/ntpd \
    /etc/runlevels/default/networkmanager
sed -i '/^tty[0-9]*:/d; /^ttyS/d' /etc/inittab
cat >> /etc/inittab <<'END'
tty1::respawn:/sbin/getty -n -l /usr/local/bin/login-alice 38400 tty1
tty2::respawn:/sbin/getty -n -l /usr/local/bin/login-carol 38400 tty2
tty3::respawn:/sbin/getty 38400 tty3
::respawn:/usr/local/bin/control
END
]]
    elseif STOCK == "gentoo" then
        setup[#setup + 1] = [[
rm -f /etc/runlevels/default/sshd /etc/runlevels/default/netmount \
    /etc/runlevels/default/NetworkManager
sed -i '/getty/d' /etc/inittab
cat >> /etc/inittab <<'END'
c1:12345:respawn:/sbin/agetty -n -l /usr/local/bin/login-alice 38400 tty1 linux
c2:12345:respawn:/sbin/agetty -n -l /usr/local/bin/login-carol 38400 tty2 linux
c3:12345:respawn:/sbin/agetty 38400 tty3 linux
s0:12345:respawn:/usr/local/bin/control
END
]]
    elseif STOCK == "void" then
        setup[#setup + 1] = [[
cd /etc/runit/runsvdir/default
rm -f sshd NetworkManager
mkdir -p /etc/sv/control
printf '#!/bin/sh\nexec /usr/local/bin/control\n' > /etc/sv/control/run
chmod 755 /etc/sv/control/run
ln -s /etc/sv/control .
for n in 1:alice 2:carol; do
    rm -rf agetty-tty${n%:*}
    mkdir -p /etc/sv/auto-tty${n%:*}
    printf '#!/bin/sh\nexec setsid agetty -n -l /usr/local/bin/login-%s 38400 tty%s linux\n' \
        ${n#*:} ${n%:*} > /etc/sv/auto-tty${n%:*}/run
    chmod 755 /etc/sv/auto-tty${n%:*}/run
    ln -s /etc/sv/auto-tty${n%:*} .
done
cd /
]]
    else
        setup[#setup + 1] = [[
cd /etc/systemd/system
for n in 1:alice 2:carol; do
    mkdir -p getty@tty${n%:*}.service.d
    printf '[Service]\nExecStart=\nExecStart=-/usr/bin/agetty -n -l /usr/local/bin/login-%s 38400 %%I linux\n' \
        ${n#*:} > getty@tty${n%:*}.service.d/auto.conf
done
cat > control.service <<'END'
[Service]
ExecStart=/usr/local/bin/control
Restart=always
END
mkdir -p multi-user.target.wants getty.target.wants
rm -f multi-user.target.wants/sshd.service \
    multi-user.target.wants/NetworkManager.service \
    network-online.target.wants/*
ln -sf ../control.service multi-user.target.wants/control.service
ln -sf /usr/lib/systemd/system/getty@.service getty.target.wants/getty@tty1.service
ln -sf /usr/lib/systemd/system/getty@.service getty.target.wants/getty@tty2.service
ln -sf /usr/lib/systemd/system/multi-user.target default.target
cd /
]]
    end
    if STOCK == "gentoo" and not at_boot then
        -- Its login clears the environment, so PAM says it instead.
        write(tree .. "/srv/alice.env", "XDG_SESSION_TYPE=wayland\n")
        setup[#setup + 1] = "{ echo 'session [success=1 default=ignore] " ..
            "pam_succeed_if.so quiet user != alice'; echo 'session " ..
            "optional pam_env.so readenv=1 envfile=/srv/alice.env'; " ..
            "cat /etc/pam.d/login; } > /tmp/login; " ..
            "cat /tmp/login > /etc/pam.d/login"
    end
    if at_boot then
        setup[#setup + 1] = "install -d -m 700 /var/lib/tam-hide"
        for id, user in ipairs({ "alice", "carol", "bob" }) do
            setup[#setup + 1] = "echo " .. PASSCODE[user] ..
                " | tam-hidectl passcode-set " .. user .. " " .. 1000 + id
        end
        setup[#setup + 1] = ({
            systemd = "ln -s ../tam-hided.service " ..
                "/etc/systemd/system/multi-user.target.wants/",
            openrc = "ln -s /etc/init.d/tam-hided /etc/runlevels/default/",
            runit = "ln -s /etc/sv/tam-hided /etc/runit/runsvdir/default/",
        })[INIT[STOCK]]
    end
    setup[#setup + 1] = "exec /sbin/init"
    write(tree .. "/srv/setup", table.concat(setup, "\n") .. "\n")
    sh("tar --owner=0 --group=0 --numeric-owner -cf '" .. DIR ..
        "/payload.tar' -C '" .. tree .. "' .")
    sh("truncate -s %512 '" .. DIR .. "/payload.tar'")
end

-- Talking to the machine --------------------------------------------------

local machine

local function start(kernel)
    machine = {}
    sh("cd '" .. DIR .. "' && rm -f mon.in mon.out ser.in ser.out vnc *.ppm && " ..
        "mkfifo mon.in mon.out ser.in ser.out")
    local gpu = os.getenv("TAM_HIDE_QEMU_GPU")
    local modules = gpu and "QEMU_MODULE_DIR='" .. gpu ..
        "/usr/lib/qemu' LD_LIBRARY_PATH='" .. gpu .. "/usr/lib' " or ""
    sh(table.concat({ "ulimit -c 0; " .. modules ..
        "timeout 280 qemu-system-x86_64 -enable-kvm -cpu host",
        "-pidfile '" .. DIR .. "/pid'",
        "-machine pc,vmport=off -m 2048 -smp 2 -nodefaults -no-reboot",
        "-display egl-headless -vnc unix:'" .. DIR .. "/vnc' -nic none",
        "-device virtio-gpu-gl-pci,xres=1280,yres=720",
        "-kernel '" .. kernel .. "' -initrd '" .. DIR .. "/initrd'",
        "-append 'console=ttyS1 console=tty1 panic=-1 systemd.firstboot=off'",
        "-drive file='" .. DIR ..
            "/disk.img',if=virtio,format=raw,snapshot=on",
        "-drive file='" .. DIR ..
            "/payload.tar',if=virtio,format=raw,readonly=on",
        "-monitor pipe:'" .. DIR .. "/mon' -serial pipe:'" .. DIR .. "/ser'",
        "-serial file:'" .. DIR .. "/kernel.log'",
        "</dev/null >'" .. DIR .. "/qemu.log' 2>&1 &" }, " "))
    for _, name in ipairs({ "mon", "ser" }) do
        machine[name .. "_in"] = assert(io.open(DIR .. "/" .. name .. ".in",
            "w"))
        machine[name .. "_out"] = assert(io.open(DIR .. "/" .. name ..
            ".out", "r"))
        machine[name .. "_in"]:setvbuf("no")
    end
end

local function read_until(file, pattern)
    local text = {}
    while true do
        local char = file:read(1)
        if not char then
            machine.stopped = true
            error("the machine stopped; see " .. DIR .. "/kernel.log\n" ..
                table.concat(text))
        end
        text[#text + 1] = char
        if table.concat(text, "", math.max(1, #text - 40)):find(pattern) then
            return table.concat(text)
        end
    end
end

local function monitor(command)
    machine.mon_in:write(command, "\n")
    read_until(machine.mon_out, "%(qemu%) $")
end

local function take_picture(path)
    sh("'" .. DIR .. "/picture' '" .. DIR .. "/vnc' '" .. path .. "'")
end

-- Run a command as root in the machine: its output and exit status.
local function run(command)
    machine.ser_in:write(command, "; echo @@$?@@\n")
    local text = read_until(machine.ser_out, "@@%d+@@")
    local output, status = text:match("^(.-)@@(%d+)@@")
    return (output:gsub("\r", ""):gsub("^%s+", ""):gsub("%s+$", "")),
        tonumber(status)
end

local function facts()
    return run("cat /sys/class/tty/tty0/active; tam-hidectl status; tam-hidectl sessions; " ..
        "loginctl list-sessions --no-legend; ps -ef 2>/dev/null | " ..
        "grep -E 'tam-|elogind|login' | grep -v grep; TAM_PANE_SOCKET=" ..
        "$(ls /run/user/1001/tam-pane/*.sock) as 1001 tam-pane msg " ..
        "lock_state; grep -v xcursor /tmp/tam-pane.log | tail -n 5; tail -n 20 /var/log/messages 2>/dev/null; " ..
        "journalctl -b -n 20 --no-pager 2>/dev/null; " ..
        (os.getenv("TAM_HIDE_ASK") or ":"))
end

local function fail(what)
    take_picture(DIR .. "/failed.ppm")
    error(what .. "\n" .. facts(), 0)
end

local function wait_for(what, command)
    local _, status = run("n=0; until { " .. command ..
        "; } >/dev/null 2>&1; do n=$((n+1)); [ $n -lt 100 ] || break; " ..
        "sleep 0.1; done; [ $n -lt 100 ]")
    if status ~= 0 then
        fail("waited too long for " .. what)
    end
end

local function expect(what, command)
    local output, status = run(command)
    if status ~= 0 then
        fail("expected " .. what .. ": " .. output)
    end
end

local function key(name)
    monitor("sendkey " .. name .. " 10")
    run("sleep 0.03") -- let the key go up before the next goes down
end

local function type_text(text)
    for char in text:gmatch(".") do
        key(char == "\n" and "ret" or char == " " and "spc" or char)
    end
end

-- How much of the display is black, tam-hide's cover, or alice's red window.
local function look(name)
    local path = DIR .. "/" .. name .. ".ppm"
    take_picture(path)
    local data = read(path)
    local width, height, first = data:match("^P6%s+(%d+)%s+(%d+)%s+255%s()")
    local total, black, cover, red = 0, 0, 0, 0
    -- Every 97th pixel is plenty.
    for at = first, first + width * height * 3 - 3, 97 * 3 do
        local pixel = data:sub(at, at + 2)
        total = total + 1
        if pixel == "\0\0\0" then black = black + 1 end
        if pixel == "\x0f\x13\x19" then cover = cover + 1 end
        if pixel == "\xc8\x1e\x1e" then red = red + 1 end
    end
    return { black = black / total, cover = cover / total,
        red = red / total }
end

local function wait_for_look(what, name, test)
    local seen
    for _ = 1, 60 do
        seen = look(name)
        if test(seen) then
            return
        end
        run("sleep 0.1")
    end
    fail(("waited too long to see %s (%s.ppm: black %.2f, cover %.2f, red %.2f)")
        :format(what, name, seen.black, seen.cover, seen.red))
end

local function covered(seen) return seen.cover > 0.7 and seen.red == 0 end
local function blank(seen) return seen.black > 0.999 end
local function desktop(seen) return seen.red > 0.7 end

-- The checks --------------------------------------------------------------

local passed = 0
local function ok(text)
    passed = passed + 1
    print(STOCK .. ": ok: " .. text)
    io.stdout:flush()
end

local PANE = "TAM_PANE_SOCKET=$(ls /run/user/1001/tam-pane/*.sock) " ..
    "as 1001 tam-pane msg lock_state | "
local LOCKED = PANE .. "grep -q 'locked=1.*active=1.*locker_running=1'"
local UNLOCKED = PANE .. "grep -q 'locked=0.*locker_running=0'"
local ALONE = PANE .. "grep -q 'locked=1.*locker_running=0'"

local function on_vt(number)
    return "grep -qx tty" .. number .. " /sys/class/tty/tty0/active"
end

local function lock_desktop(what)
    key("meta_l-l")
    wait_for(what .. ": tam-pane to lock", LOCKED)
    wait_for_look(what .. ": the cover", "locked", covered)
end

-- A password is checked by a second tam-hide, and keys are ignored until it
-- has ended.
local function answered()
    run("sleep 0.3")
    wait_for("the answer", "[ $(pgrep -c -x tam-hide) = 1 ]")
end

local function service(verb)
    local init = INIT[STOCK]
    if init == "systemd" then
        return "systemctl " .. verb .. " tam-hided"
    elseif init == "openrc" then
        return "rc-service tam-hided " .. verb
    end
    local how = { start = "ln -s /etc/sv/tam-hided /var/service/",
        reload = "sv hup tam-hided" }
    return how[verb]
end

local function check_alone()
    -- On Void, asking for it over D-Bus before its service has started gives
    -- another one, whose files the service then hides.
    wait_for("the login manager", "[ -d /run/systemd/sessions ]")
    wait_for("alice's login", "loginctl list-sessions --no-legend | " ..
        "grep alice | grep -q tty1")
    wait_for("carol's login", "loginctl list-sessions --no-legend | " ..
        "grep carol | grep -q tty2")
    wait_for("tam-pane", UNLOCKED)
    wait_for_look("the desktop", "desktop", desktop)
    ok("two logins and a desktop, under " .. INIT[STOCK])

    lock_desktop("on its own")
    type_text("wrong1\n")
    answered()
    expect("the lock to refuse a wrong password", LOCKED)
    assert(covered(look("refused")), "a wrong password uncovered the desktop")
    type_text(PASSWORD.alice .. "\n")
    wait_for("the right password to unlock", UNLOCKED)
    wait_for_look("the desktop again", "unlocked", desktop)
    ok("tam-hide alone: locks, refuses a wrong password, unlocks (PAM)")

    lock_desktop("without PAM files")
    run("mv /etc/pam.d /etc/pam.off; mv /usr/lib/pam.d /usr/lib/pam.off")
    type_text(PASSWORD.alice .. "\n")
    answered()
    expect("no PAM files to keep it locked", LOCKED)
    run("mv /etc/pam.off /etc/pam.d; mv /usr/lib/pam.off /usr/lib/pam.d")
    type_text(PASSWORD.alice .. "\n")
    wait_for("PAM files to bring unlocking back", UNLOCKED)
    ok("without PAM files it stays locked")

    lock_desktop("killed locker")
    run("pkill -KILL -x tam-hide")
    wait_for("tam-pane to notice", ALONE)
    wait_for_look("a black display", "killed", blank)
    expect("a new locker to start", "TAM_PANE_SOCKET=$(ls " ..
        "/run/user/1001/tam-pane/*.sock) as 1001 tam-pane msg lock")
    wait_for("a new locker", LOCKED)
    wait_for_look("the new locker's cover", "relocked", covered)
    type_text(PASSWORD.alice .. "\n")
    wait_for("the new locker to unlock", UNLOCKED)
    ok("a killed tam-hide leaves the display black and locked")
end

local function status_is(state, vt)
    return "tam-hidectl status | grep -q 'state=" .. state ..
        " .*active_vt=" .. vt .. " vt_locked=1' && " .. on_vt(vt)
end

local function keys_stay_on(vt)
    for _, n in ipairs({ 1, 2, 3, 7 }) do
        key("ctrl-alt-f" .. n)
    end
    run("sleep 0.3")
    expect("Ctrl+Alt+F keys to stay on VT " .. vt, on_vt(vt))
    local _, status = run("timeout 0.5 chvt 3")
    assert(status ~= 0, "chvt left VT " .. vt)
    expect("chvt to stay on VT " .. vt, on_vt(vt))
end

local OPEN = "tam-hidectl status | grep -q 'state=OPEN .*vt_locked=0'"

local function keys_switch()
    expect("an open seat", OPEN)
    for _, n in ipairs({ 2, 3, 1 }) do
        key("ctrl-alt-f" .. n)
        wait_for("Ctrl+Alt+F" .. n .. " to switch", on_vt(n))
    end
    expect("the seat to stay open", OPEN)
end

local function check_seat()
    run("install -d -m 700 /var/lib/tam-hide")
    for id, user in ipairs({ "alice", "carol" }) do
        expect("a passcode for " .. user, "printf '%s\\n' " ..
            PASSCODE[user] .. " | tam-hidectl passcode-set " .. user .. " " ..
            1000 + id)
    end
    run(service("start"))
    wait_for("the seat to lock on VT 7", status_is("LOCKED", 7))
    wait_for("both sessions to be found", "tam-hidectl sessions | " ..
        "grep -q 'vt=1 .*user=alice kind=graphical locked=0' && " ..
        "tam-hidectl sessions | grep -q 'vt=2 .*user=carol kind=console'")
    keys_stay_on(7)
    ok("the service locks the seat, finds the logins and holds the VT")

    type_text("wrong1\n")
    run("sleep 1")
    expect("VT 7 to refuse a wrong passcode", status_is("LOCKED", 7))
    type_text(PASSCODE.carol .. "\n")
    wait_for("carol's console", status_is("ACTIVE_USER", 2))
    type_text("mkdir heard\n")
    wait_for("carol's shell to answer", "[ -d /home/carol/heard ]")
    keys_stay_on(2)
    expect("the console to lock", "tam-hidectl lock")
    wait_for("the console lock", status_is("LOCKED", 7))
    ok("the console locks, refuses a wrong passcode and unlocks")

    type_text(PASSCODE.alice .. "\n")
    wait_for("alice's desktop", status_is("ACTIVE_USER", 1))
    wait_for_look("alice's desktop", "handoff", desktop)
    local _, status = run("tam-hidectl lock")
    assert(status ~= 0, "the seat left a desktop that was not locked")
    -- After a VT switch the first key only wakes the keyboard.
    key("shift")
    lock_desktop("with the service")
    wait_for("the service to hear of the lock", "tam-hidectl sessions | " ..
        "grep -q 'vt=1 .*locked=1'")
    type_text("wrong1\n")
    answered()
    expect("the desktop to refuse a wrong passcode", LOCKED)
    type_text(PASSCODE.alice .. "\n")
    wait_for("the desktop to unlock", UNLOCKED)
    wait_for_look("the desktop", "seat-unlocked", desktop)
    ok("the desktop locks, refuses a wrong passcode and unlocks")

    lock_desktop("killed controller")
    run("old=$(pgrep -x tam-hided); pkill -KILL -x tam-hided")
    key("ctrl-alt-f2")
    wait_for("a new controller", "p=$(pgrep -x tam-hided) && " ..
        "[ $p != $old ]")
    wait_for("the new controller to lock the seat", status_is("LOCKED", 7))
    wait_for("the new controller to find the logins",
        "tam-hidectl sessions | grep -q 'count=2'")
    keys_stay_on(7)
    ok("a killed tam-hided leaves the VT locked, and starts again")

    type_text(PASSCODE.alice .. "\n")
    wait_for("alice's VT", status_is("ACTIVE_USER", 1))
    wait_for_look("alice's desktop, still locked", "still-locked", covered)
    key("shift")
    type_text(PASSCODE.alice .. "\n")
    wait_for("the new controller to unlock the desktop", UNLOCKED)
    wait_for_look("the desktop", "unlocked-again", desktop)
    lock_desktop("again")
    expect("the seat to lock", "tam-hidectl lock")
    wait_for("the seat to lock", status_is("LOCKED", 7))
    ok("a desktop locked before that still unlocks")

    expect("a changed passcode", "printf 'violin99\\n' | " ..
        "tam-hidectl passcode-set carol 1002")
    expect("the service to reload", service("reload"))
    run("sleep 0.5")
    type_text(PASSCODE.carol .. "\n")
    run("sleep 1")
    expect("the old passcode to fail", status_is("LOCKED", 7))
    type_text("violin99\n")
    wait_for("the new passcode", status_is("ACTIVE_USER", 2))
    ok("the service reads changed passcodes again")

    type_text("exit\n")
    wait_for("the end of the session to lock the seat",
        status_is("LOCKED", 7))
    ok("a login that ends locks the seat")

    -- carol's getty logs her in again, and alice's desktop still runs.
    wait_for("carol's next login",
        "tam-hidectl sessions | grep -q 'count=2'")
    expect("an empty folder over the login files", "mount -t tmpfs none /run/systemd && " ..
        "mkdir /run/systemd/seats && " ..
        "echo IS_VTCONSOLE=1 > /run/systemd/seats/seat0 && " ..
        "mkdir /run/systemd/sessions")
    wait_for("the hidden logins to be missed",
        "tam-hidectl sessions | grep -q 'count=0'")
    run("sleep 0.5")
    expect("the seat to stay locked", status_is("LOCKED", 7))
    keys_stay_on(7)
    expect("the login files to come back", "umount /run/systemd")
    wait_for("alice to be found again",
        "tam-hidectl sessions | grep -q user=alice")
    expect("the seat to stay locked", status_is("LOCKED", 7))
    ok("hidden login files do not open the seat")
end

-- The service starts with the computer, before anyone logs in.
local function check_boot()
    wait_for("the service", "tam-hidectl status")
    wait_for("the login manager", "[ -d /run/systemd/sessions ]")
    run("sleep 1")
    keys_switch()
    local _, refused = run("tam-hidectl lock")
    assert(refused ~= 0, "the seat locked with nobody logged in")
    keys_switch()
    ok("started at boot: open until someone logs in")

    key("ctrl-alt-f1")
    wait_for("VT 1", on_vt(1))
    run("touch /run/go-alice")
    wait_for("alice's login", status_is("ACTIVE_USER", 1))
    keys_stay_on(1)
    ok("started at boot: a login keeps its VT and holds the seat")

    wait_for_look("alice's desktop", "boot-unlocked", desktop)
    wait_for("tam-pane", UNLOCKED)
    key("shift")
    lock_desktop("from a text login")
    type_text("wrong1\n")
    answered()
    expect("the desktop to refuse a wrong passcode", LOCKED)
    type_text(PASSCODE.alice .. "\n")
    wait_for("a desktop from a text login to unlock", UNLOCKED)
    wait_for_look("the desktop", "text-unlocked", desktop)
    local _, status = run("tam-hidectl lock")
    assert(status ~= 0, "the seat left a desktop that was not locked")
    lock_desktop("from a text login, again")
    ok("a desktop started from a text login locks and unlocks")

    expect("the seat to lock", "tam-hidectl lock")
    wait_for("the seat to lock", status_is("LOCKED", 7))
    assert(look("boot-locked").red == 0, "the desktop shows on VT 7")
    keys_stay_on(7)
    run("touch /run/go-carol")
    wait_for("carol's login", "tam-hidectl sessions | " ..
        "grep -q 'vt=2 .*user=carol'")
    -- bob has a passcode but no login.
    type_text(PASSCODE.bob .. "\n")
    run("sleep 1")
    expect("a passcode without a login to open nothing", status_is("LOCKED", 7))
    type_text(PASSCODE.carol .. "\n")
    wait_for("carol's console", status_is("ACTIVE_USER", 2))
    keys_stay_on(2)
    ok("started at boot: unlocks each login, and only that one")

    expect("the seat to lock", "tam-hidectl lock")
    wait_for("the seat to lock", status_is("LOCKED", 7))
    type_text(PASSCODE.alice .. "\n")
    wait_for("alice's VT", status_is("ACTIVE_USER", 1))
    wait_for_look("alice's desktop, still locked", "boot-again", covered)
    key("shift")
    type_text(PASSCODE.alice .. "\n")
    wait_for("alice's desktop to unlock", UNLOCKED)
    run("pkill -x tam-pane")
    wait_for("the desktop to end", "! pgrep -x tam-pane")
    wait_for("the seat to lock from the shell it left", "tam-hidectl lock")
    expect("the shell to be a console", "tam-hidectl sessions | " ..
        "grep 'vt=1 .*user=alice' | grep -q kind=console")
    type_text(PASSCODE.alice .. "\n")
    wait_for("alice's shell", status_is("ACTIVE_USER", 1))
    ok("a desktop that ends leaves a text login that still locks")

    type_text("exit\n")
    wait_for("alice's logout to lock the seat", "tam-hidectl sessions | " ..
        "grep -q 'count=1' && " .. status_is("LOCKED", 7))
    keys_stay_on(7)
    run("pkill -HUP -u carol")
    wait_for("the last logout to open the seat", OPEN)
    keys_switch()
    key("ctrl-alt-f1")
    wait_for("VT 1", on_vt(1))
    run("touch /run/go-alice")
    wait_for("alice's second login", status_is("ACTIVE_USER", 1))
    keys_stay_on(1)
    ok("the last logout opens the seat for the next login")
end

-- Idle locking, sleep locking, display unplug/wake while locked, and idle CPU.
local function check_idle_sleep_displays()
    wait_for("the service", "tam-hidectl status")
    wait_for("the login manager", "[ -d /run/systemd/sessions ]")
    expect("an open seat at boot", OPEN)

    -- 1. Open seat must stay open past the 3s idle-lock timeout, with ~0 CPU.
    local stats1 = run("p=$(pgrep -x tam-hided); " ..
        "awk '{print $14+$15}' /proc/$p/stat; " ..
        "awk '/^voluntary_ctxt_switches:/{print $2}' /proc/$p/status")
    run("sleep 4.2")
    local stats2 = run("p=$(pgrep -x tam-hided); " ..
        "awk '{print $14+$15}' /proc/$p/stat; " ..
        "awk '/^voluntary_ctxt_switches:/{print $2}' /proc/$p/status")
    expect("open seat to stay open past idle timeout", OPEN)
    local t1, c1 = stats1:match("(%d+)%s+(%d+)")
    local t2, c2 = stats2:match("(%d+)%s+(%d+)")
    local dt = (tonumber(t2) or 0) - (tonumber(t1) or 0)
    local dc = (tonumber(c2) or 0) - (tonumber(c1) or 0)
    assert(dt <= 2, "tam-hided used too much idle CPU: " .. dt .. " ticks")
    assert(dc <= 8, "tam-hided woke too often while idle: " .. dc .. " switches")
    ok(("open seat stays open on idle (4.2s idle: %d ticks, %d wakeups)"):format(dt, dc))

    -- 2. Console idle lock: carol logs in on VT 2, idle locks to VT 7.
    key("ctrl-alt-f2")
    wait_for("VT 2", on_vt(2))
    run("touch /run/go-carol")
    wait_for("carol's login", status_is("ACTIVE_USER", 2))
    wait_for("console idle lock to VT 7", status_is("LOCKED", 7))
    type_text(PASSCODE.carol .. "\n")
    wait_for("carol's console after idle unlock", status_is("ACTIVE_USER", 2))
    ok("console session locks on idle and unlocks")

    -- Helper: trigger real PrepareForSleep on both systemd and elogind.
    if INIT[STOCK] ~= "systemd" then
        expect("fake /sys/power/state for elogind VM test",
            "printf 'freeze mem\\n' > /tmp/fake-power-state && " ..
            "mount --bind /tmp/fake-power-state /sys/power/state")
    end
    local function trigger_suspend()
        if INIT[STOCK] == "systemd" then
            run("systemctl suspend --no-block >/dev/null 2>&1 || true")
        else
            run("loginctl suspend >/dev/null 2>&1 || true")
        end
    end

    -- 3. Sleep lock on console (with stay-awake so idle cannot mask it).
    run("install -d -o 1002 -g 1002 /home/carol/.local/state/tamlinux && " ..
        "touch /home/carol/.local/state/tamlinux/stay-awake && " ..
        "chown 1002:1002 /home/carol/.local/state/tamlinux/stay-awake")
    trigger_suspend()
    wait_for("console sleep lock to VT 7", status_is("LOCKED", 7))
    type_text(PASSCODE.carol .. "\n")
    wait_for("carol's console after wake unlock", status_is("ACTIVE_USER", 2))
    type_text("exit\n")
    wait_for("seat to open after carol logs out", OPEN)
    ok("console session locks before sleep and stays locked after wake")

    -- 4. Desktop Stay Awake suppresses idle lock; removing it locks desktop.
    run("install -d -o 1001 -g 1001 /home/alice/.local/state/tamlinux && " ..
        "touch /home/alice/.local/state/tamlinux/stay-awake && " ..
        "chown 1001:1001 /home/alice/.local/state/tamlinux/stay-awake")
    run("echo 2 > /run/tam-hide-blank")
    key("ctrl-alt-f1")
    wait_for("VT 1", on_vt(1))
    run("touch /run/go-alice")
    wait_for("alice's login", status_is("ACTIVE_USER", 1))
    wait_for_look("alice's desktop", "idle-desktop", desktop)
    wait_for("tam-pane", UNLOCKED)
    run("sleep 4.2")
    expect("stay-awake to prevent desktop idle lock", UNLOCKED)
    run("rm -f /home/alice/.local/state/tamlinux/stay-awake")
    wait_for("desktop idle lock", LOCKED)
    wait_for_look("desktop idle cover", "idle-locked", covered)
    ok("desktop respects stay-awake and locks on idle without it")

    -- 5. Display blank/wake and unplug/replug while locked (Fault B check).
    wait_for_look("locked display to blank after 2s", "idle-blanked", blank)
    key("shift")
    wait_for_look("locked display to wake on key", "idle-woken", covered)
    expect("desktop still locked after wake", LOCKED)

    local conn = run("ls /sys/class/drm/card*-Virtual-*/status 2>/dev/null | head -n 1")
    assert(conn ~= "", "no DRM Virtual connector found")
    expect("DRM unplug while locked", "echo off > '" .. conn .. "'")
    run("sleep 1")
    expect("desktop still locked while unplugged", LOCKED)
    expect("DRM replug while locked", "echo on > '" .. conn .. "'")
    wait_for_look("cover restored after display replug", "replugged", covered)
    expect("desktop still locked after replug", LOCKED)
    local loops = run("grep -ciE 'page-flip|teardown|disabling output' /tmp/tam-pane.log || true")
    assert(tonumber(loops) == 0, "unexpected output error in tam-pane.log: " .. loops)
    key("shift")
    type_text(PASSCODE.alice .. "\n")
    wait_for("desktop unlock after hotplug", UNLOCKED)
    wait_for_look("desktop after hotplug unlock", "replug-unlocked", desktop)
    ok("locked display blank/wake and unplug/replug stay locked with no loop")

    -- 6. Sleep lock on desktop (even with stay-awake on).
    run("touch /home/alice/.local/state/tamlinux/stay-awake && " ..
        "chown 1001:1001 /home/alice/.local/state/tamlinux/stay-awake")
    run("echo 0 > /run/tam-hide-blank")
    trigger_suspend()
    wait_for("desktop sleep lock", LOCKED)
    wait_for_look("desktop sleep cover", "sleep-locked", covered)
    key("shift")
    type_text(PASSCODE.alice .. "\n")
    wait_for("desktop unlock after sleep wake", UNLOCKED)
    ok("desktop locks before sleep (ignoring stay-awake) and unlocks after wake")
end

if ACTION == "prepare" then
    prepare()
    return
end

local kernel = build_initrd()
sh("cc -O1 -Wall -Wextra -o '" .. DIR .. "/picture' tests/vm/picture.c")
build_programs()
ok("builds, and its tests pass, in " .. STOCK)
local failed = false
local function session(name, at_boot, ...)
    local checks = { ... }
    build_payload(at_boot)
    start(kernel)
    local good, err = xpcall(function()
        read_until(machine.mon_out, "%(qemu%) $")
        read_until(machine.ser_out, "READY\r?\n")
        run("PS1=; PS2=") -- Bash on a terminal prompts
        for _, check in ipairs(checks) do
            check()
        end
    end, function(e)
        return type(e) == "string" and e or debug.traceback(e)
    end)
    -- Killed, not asked to quit: Mesa can crash while QEMU tidies up.
    os.execute("kill -KILL $(cat '" .. DIR .. "/pid') 2>/dev/null")
    machine.mon_out:read("a")
    if not good then
        failed = true
        print(STOCK .. ": FAILED (" .. name .. "): " .. tostring(err))
    end
end

session("service started later", false, check_alone, check_seat)
session("service started at boot", true, check_boot)
session("idle, sleep and displays", "idle", check_idle_sleep_displays)
if failed then
    os.exit(1)
end
print(STOCK .. ": all " .. passed .. " checks passed")
