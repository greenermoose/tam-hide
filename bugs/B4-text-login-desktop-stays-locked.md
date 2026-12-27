# B4: a desktop started from a text login cannot be unlocked

- **Status:** Fix available
- **Severity:** critical
- **Affected versions:** 0.3.0 to 0.3.8
- **Fixed in:** 0.3.9
- **Reported:** 2026-12-26, Claude Opus 5.6
- **Found by:** `make test-vm`, written for 0.3.9

## What happens

Someone logs in on a VT, starts tam-pane from there and locks. While
`tam-hided` runs, the lock screen refuses the correct passcode.

## What should happen

The passcode unlocks the desktop.

## Steps to reproduce

`make test-vm` on 0.3.8 with the test from 0.3.9. On a computer,
`loginctl show-session` says `Type=tty` for such a desktop.

## Cause

The login manager keeps the type of the login, so `tam-hided` took the
desktop for a console. It takes passcodes only from the lock screen of a
desktop. It also did not ask such a desktop to lock before the seat left it.

## Fix and verification

When the login's own `tam-hide` reports a lock, the login counts as a
desktop. It is a console again when that login ends, or when the desktop
has ended and the kernel says its VT shows text. Before its first lock,
the login still counts as a console, so the seat can leave an unlocked
desktop then. VT switching stays blocked, and only its owner's passcode
goes back to it.

Tests: `test_desktop_from_text_login`, and in `tests/vm.lua` "a desktop
started from a text login locks and unlocks" and "a desktop that ends leaves
a text login that still locks", on all four rootstocks.
