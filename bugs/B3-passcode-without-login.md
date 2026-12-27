# B3: a passcode without a login opens nothing

- **Status:** Fix available
- **Severity:** critical
- **Affected versions:** 0.2.0 to 0.3.9
- **Fixed in:** 0.3.10
- **Reported:** 2026-12-26, Claude Opus 5.6
- **Found by:** `make test-vm`, written for 0.3.9

## What happens

With `tam-hided` started at boot, the seat is locked on VT 7 before anyone
has logged in. The correct passcode of someone who has no login leaves the
seat on VT 7. The kernel blocks VT switching, so that person cannot reach a
login prompt either. If nobody is logged in, everyone is shut out until root
helps over SSH or the computer starts without the service.

## What should happen

Fred decided on 2026-12-26: the seat stays unlocked until someone logs in.

## Steps to reproduce

`make test-vm` of 0.3.9. In the run with the service started at boot, bob has
a passcode and no login; the seat stays `LOCKED`.

## Cause

It is how the seat was designed: a passcode chooses among logins that
exist. The earlier VM checks always had one.

## Fix and verification

The seat has a new state, `OPEN`, before the first login and after the last
logout. `arch/seat-control.md` describes it.

While someone else is logged in, a passcode without a login still opens
nothing, and VT switching is blocked. The other person has to log out first.

Tests: `test_open_until_login`, and in `tests/vm.lua` "open until someone
logs in", "a login keeps its VT and holds the seat" and "the last logout
opens the seat for the next login", on all four rootstocks.
