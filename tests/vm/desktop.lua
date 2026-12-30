-- tam-pane configuration for tests/vm.lua: a red window that must never show
-- while the desktop is locked, and a key that locks.
tp.on("startup", function()
    tp.spawn{ "tam-last", "-e", "sh", "-c",
        -- Again and again, because the window may still change size.
        "while :; do printf '\\033[48;2;200;30;30m\\033[2J\\033[?25l'; " ..
            "sleep 0.2; done" }
end)

-- For "tam-pane msg lock", which starts a new locker after one has died
-- (and which tam-hided uses for idle/sleep desktop locking).
tp.config{ locker = "/usr/local/bin/tam-hide-lock" }

tp.bind("Meta+l", function()
    tp.lock{ "/usr/local/bin/tam-hide-lock" }
end)
