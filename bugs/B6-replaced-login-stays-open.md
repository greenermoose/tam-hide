# B6: a login that is replaced at once does not lock the seat

- **Status:** Fix available
- **Severity:** high
- **Affected versions:** 0.3.0 to 0.3.8
- **Fixed in:** 0.3.9
- **Reported:** 2026-12-26, Claude Opus 5.6
- **Found by:** `make test-vm`, written for 0.3.9

## What happens

A login ends and another of the same person starts on the same VT at once.
The seat stays open instead of going back to VT 7. A new desktop also
inherits the old one's confirmed lock.

## What should happen

The end of a login locks the seat.

## Steps to reproduce

Log out of a console whose getty logs the same person in again. It depends
on timing; Void showed it once in several runs.

## Cause

Logins were compared by VT, user and kind only.

## Fix and verification

They are compared by the login manager's session ID too. Test:
`test_replaced_session`.
