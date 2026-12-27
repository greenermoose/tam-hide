# B5: a locked desktop cannot be unlocked after tam-hided restarts

- **Status:** Fix available
- **Severity:** critical
- **Affected versions:** 0.3.0 to 0.3.8
- **Fixed in:** 0.3.9
- **Reported:** 2026-12-26, Claude Opus 5.6
- **Found by:** `make test-vm`, written for 0.3.9

## What happens

A desktop is locked, and `tam-hided` stops and starts again. The desktop's
lock screen then refuses the correct passcode.

## What should happen

The passcode unlocks the desktop.

## Steps to reproduce

Lock a desktop, `pkill -9 tam-hided`, let the service start it again, enter
the passcode on VT 7, then again on the desktop.

## Cause

`tam-hide` reports a lock once, when it happens. The new `tam-hided` does
not know of it and answers `ERR permission_denied`.

## Fix and verification

On that answer, a `tam-hide` whose lock the compositor has confirmed reports
it again and repeats the passcode once. "a desktop locked before that still
unlocks" in `tests/vm.lua` passes on all four rootstocks.
