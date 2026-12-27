# B3: a passcode without a login opens nothing

- **Status:** Confirmed
- **Severity:** critical
- **Affected versions:** 0.2.0 to 0.3.9
- **Fixed in:**
- **Reported:** 2026-12-26, Claude Opus 5.6
- **Found by:** `make test-vm`, written for 0.3.9

## What happens

With `tam-hided` started at boot, the seat is locked on VT 7 before anyone
has logged in. The correct passcode of someone who has no login leaves the
seat on VT 7. The kernel blocks VT switching, so that person cannot reach a
login prompt either. If nobody is logged in, everyone is shut out until root
helps over SSH or the computer starts without the service.

## What should happen

To be decided. For example, a correct passcode could open a login prompt on
a free VT, or `tam-hided` could leave the seat alone until someone has
logged in.

## Steps to reproduce

`make test-vm`. In the run with the service started at boot, bob has a
passcode and no login; the seat stays `LOCKED`.

## Cause

It is how the seat was designed: a passcode chooses among logins that
exist. The earlier VM checks always had one.

## Fix and verification

Needs a design before the service starts at boot on any real computer.
