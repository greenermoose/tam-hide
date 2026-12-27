# B2: logins are never found when the login manager starts later

- **Status:** Fix available
- **Severity:** critical
- **Affected versions:** 0.3.0 to 0.3.9
- **Fixed in:** 0.3.10; 0.3.9 fixed most of it
- **Reported:** 2026-12-26, Claude Opus 5.6
- **Found by:** `make test-vm`, written for 0.3.9

## What happens

When `tam-hided` starts before elogind, it locks the seat and never finds
any login. `tam-hidectl sessions` says `count=0` for good, and no passcode
opens anything.

## What should happen

Logins are found whenever the login manager starts.

## Steps to reproduce

On 0.3.8, `lua tests/vm.lua run void`, with the test from 0.3.9. runit
starts all services at once. The OpenRC file asks for elogind first, so
Alpine passed.

## Cause

`session_watcher_init()` asked for the sd-login monitor once. The monitor
needs `/run/systemd/sessions`, which elogind makes when it starts.
elogind's service on Void also mounts a new `/run/systemd`, which hides the
files a monitor was already watching.

## Fix and verification

The watcher waits for that folder with inotify and looks again whenever the
mount table changes. There is no timer. "started at boot: the seat is
locked, and later logins are found" in `tests/vm.lua` failed on Void with
0.3.8 and passes on all four rootstocks with 0.3.9.

0.3.9 could still miss a mount. The mount table reports a change once, and
`poll()` took the report before the code asked for it. The report also comes
just before the new folder can be seen. 0.3.10 waits for the mount to finish
and then, at every event, compares the folder it watches with the one at that
path. "hidden login files do not open the seat" in `tests/vm.lua` checks it.
