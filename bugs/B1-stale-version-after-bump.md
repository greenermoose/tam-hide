# B1: a rebuild after a version bump keeps the old version

- **Status:** Confirmed
- **Severity:** low
- **Affected versions:** 0.3.2 and 0.3.3 at least; the Makefile rule
  is older
- **Fixed in:**
- **Reported:** 2026-11-30, Claude Opus 5.5
- **Found by:** checking installed versions in the libtam 0.20.7
  consumer upgrade (libtam work/W36). The same flaw is tam-clam
  bugs/B1.

## What happens

After VERSION changes, `make` and `make install` do not relink
tam-hide, tam-hided or tam-hidectl. `--version` and the daemon's ready
line keep the old number. On 2026-11-30, `make install` of 0.3.3 put a
binary reporting `tam-hide 0.3.2` in ~/.local/bin, until `make clean`.

## What should happen

Changing VERSION rebuilds every binary compiled with
`-DTAM_HIDE_VERSION`.

## Steps to reproduce

1. `make`; `build/tam-hide --version` prints VERSION.
2. Change VERSION and run `make` again: nothing is rebuilt, and
   `--version` prints the old number.

## Cause

`Makefile` line 9 adds `-DTAM_HIDE_VERSION=\"$(VERSION)\"` to CFLAGS.
The link rules (for example line 84, `$(BUILD)/tam-hide:`) compile
the sources straight into each binary and depend on the sources,
headers and libtam archive, but not on VERSION.

## Proposed fix

- Add `VERSION` to the prerequisites of the three binaries. Each binary
  is one compile-and-link step, so that rebuilds exactly what is
  needed.
- Or generate a version header from VERSION, as tam-data does.
- Add a test that `build/tam-hide --version` matches VERSION.

## Fix and verification
