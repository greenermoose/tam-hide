# tam-hide roadmap

`tam-hide` is Tamlinux's Wayland session locker and whole-seat VT lock
controller (`tam-hide`, `tam-hided`, `tam-hidectl`), written in C17 on
top of `libtam`.

- **Current version:** `0.4.0` (branch `dev`)
- **Progress:** Phase PH01 complete (`0.0.0`–`0.2.2` VM-verified); Phase PH02a (`0.3.0`) workstation readiness, Phase PH02b (`0.3.1` disposable KVM `tam-pane` DRM/KMS verification), non-systemd locking (`0.3.9`–`0.3.10`), and idle + sleep locking (`0.4.0`) done on `dev`; Phase PH02c (Fred-authorized live workstation rollout) next, planned for Tamlinux 0.9
- **Versioning:** Semantic versioning; minor marks a locking capability
  tier, patch fixes defects or hardens protocols and IPC.

## Phase summary

| Phase | Versions | Goal | Plan | Status |
| --- | --- | --- | --- | --- |
| **PH01** | 0.0.0–0.2.2 | Wayland `ext-session-lock-v1` locker, output blanking/wake, Argon2id whole-seat controller, and KVM VM verification | [P01-lock.md](plans/P01-lock.md) | Done (VM-verified) |
| **PH02** | 0.3.0–0.4.x | Workstation readiness (`sd-login` sync, `tty7` prompt, store reload, auto-discovery), idle/sleep locking, and `tam-pane` DRM/KMS integration | [P02-workstation.md](plans/P02-workstation.md) | In progress (`0.4.0`; rollout awaits Fred) |

## Phases and milestones

### Phase PH01: Session and whole-seat lock (0.0.0–0.2.2) — [P01-lock.md](plans/P01-lock.md)

| Version | Milestone | Status |
| --- | --- | --- |
| **0.0.0** | Repository setup, security design, and VM-verified VT seat-controller prototype (`tam-hided`) | Done (2026-11-22) |
| **0.1.0** | Wayland `ext-session-lock-v1` locker verified with `tam-pane` (PAM auth, Cairo/Pango cover, multi-output/hotplug, fail-closed) | Done (2026-11-22) |
| **0.1.1** | Output blanking and wake (`zwlr_output_power_manager_v1` + `ext_idle_notifier_v1`) under `tam-pane` | Done (2026-11-23) |
| **0.2.0** | Whole-seat VT integration: `tam-hided` session registry, lock-confirmation gate, privileged Argon2id passcode store, multi-account picker | Done (2026-11-23) |
| **0.2.1** | `libtam` sockets/passcode writes/clock, 2s per-request deadline fixing slow-client stalls, directory sync, `tam-hidectl` echo restore | Done (2026-11-26) |
| **0.2.2** | Phase 2b: cross-VT handoff fixes (`AUTH_HANDOFF`, preserved `lock_confirmed`) and disposable KVM/QEMU VM end-to-end verification (VM1–VM8) | Done (2026-11-27) |

### Phase PH02: Workstation readiness and `tam-pane` DRM/KMS integration (0.3.0–0.3.x) — [P02-workstation.md](plans/P02-workstation.md)

| Version | Milestone | Status |
| --- | --- | --- |
| **0.3.0** | Phase P2a: `sd-login` automatic `seat0` session sync, live `passcodes.db` reload (`RELOAD_STORE`/`SIGHUP`), interactive `lock_vt` console prompt, and `tam-hide` controller auto-discovery | Done (2026-11-27) |
| **0.3.1** | Phase P2b: disposable KVM/QEMU verification with `tam-pane` on DRM/KMS, `sd-login`, `tty7` prompt (fixing `autovt`/`ReserveVT=6` race and `POLLHUP` spin), and `SIGHUP` reload | Done (2026-11-27) |
| **0.3.2** | Build against `libtam` 0.20.7 | Done (2026-11-30) |
| **0.3.3** | Parse numbers with `libtam`'s strict `tam_parse` | Done (2026-11-30) |
| **0.3.4** | Vendor the session-lock and idle-notify protocol files | Done (2026-12-14) |
| **0.3.5** | Use libtam-keymap in place of libxkbcommon | Done (2026-12-14); Fred verified lock and unlock |
| **0.3.6** | Fix modifier keys that stayed down after a release | Done (2026-12-14) |
| **0.3.7** | Build with libelogind and with GCC 16 | Done (2026-12-21) |
| **0.3.8** | Test the request deadline and lock state without pauses | Done (2026-12-25) |
| **0.3.9** | Locking without systemd: OpenRC and runit services, `make test-vm` on four rootstocks, and the lockouts it found (B2, B4, B5, B6) | Done (2026-12-26) |
| **0.3.10** | The seat stays open until someone logs in (B3), and changes of the login manager's folder are not missed (B2) | Done (2026-12-26) |
| **0.3.11** | Compile each source file once | Done (2026-12-27) |
| **0.4.0** | Idle and sleep locking (`--idle-lock`, `PrepareForSleep` delay inhibitor, desktop lock dispatch, zero-spin poll loop) verified on Alpine, Arch, Gentoo and Void with display unplug/wake checks | Done (2026-12-29) |
| **0.4.x** | Phase P2c: Fred-authorized live workstation rollout with recorded rollback point | Planned (awaits Fred) |

## How a milestone is done

A milestone is done when its acceptance checks in the phase plan pass and
Fred has tried the build. When a milestone lands, bump `VERSION`, update
the phase plan's status, and update this roadmap in the same change.
