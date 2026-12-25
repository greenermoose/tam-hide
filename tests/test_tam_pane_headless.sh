#!/bin/sh
# Headless integration test: verify tam-hide's ext-session-lock-v1 engine,
# idle output blanking (ext_idle_notifier_v1 + zwlr_output_power_manager_v1),
# disabled-blanking mode, fail-closed SIGTERM, and production --ready-fd
# lock confirmation against 2-output tam-pane.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TAM_PANE="$ROOT/../tam-pane/build/tam-pane"
LOCKER="$ROOT/build/test_wayland_lock"
PROD_LOCKER="$ROOT/build/tam-hide"

if [ ! -x "$TAM_PANE" ]; then
	echo "SKIP: $TAM_PANE not found (build tam-pane first)"
	exit 0
fi
if [ ! -x "$LOCKER" ] || [ ! -x "$PROD_LOCKER" ]; then
	echo "FAIL: $LOCKER or $PROD_LOCKER not built (run make all test)" >&2
	exit 1
fi

TMPDIR_TEST=$(mktemp -d "${TMPDIR:-/tmp}/tam-hide-headless.XXXXXX")
TP_PID=""
cleanup() {
	if [ -n "$TP_PID" ]; then
		kill "$TP_PID" 2>/dev/null || true
		wait "$TP_PID" 2>/dev/null || true
	fi
	rm -rf "$TMPDIR_TEST"
}
trap cleanup EXIT INT TERM

# until_true COMMAND...: look again every 10 ms until it succeeds. Give up as
# soon as the compositor ends, or after 5 s.
until_true() {
	n=0
	until "$@" 2>/dev/null; do
		n=$((n + 1))
		[ $n -lt 500 ] && kill -0 "$TP_PID" 2>/dev/null || return 1
		sleep 0.01
	done
}

# Show the compositor's log and stop.
fail() {
	echo "FAIL: $1" >&2
	cat "$2" >&2
	exit 1
}

powered_off() {
	[ "$(grep -c '^POWER_OFF$' "$EVENTS")" -ge 2 ] && grep -q '^BLANKED$' "$EVENTS"
}

# Locked with no locker running, as tam-pane itself reports it.
locked_alone() {
	for sock in "$XDG_RUNTIME_DIR"/tam-pane/wayland-*.sock; do
		XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" TAM_PANE_SOCKET="$sock" "$TAM_PANE" msg lock_state |
			grep -q 'locked=1.*locker_running=0'
	done
}

# --- Case 1: 2 outputs, lock, idle blanking (150ms) -> 2x POWER_OFF, fail-closed SIGTERM ---
CFG="$TMPDIR_TEST/init.lua"
READY="$TMPDIR_TEST/ready"
PIDFILE="$TMPDIR_TEST/locker.pid"
EVENTS="$TMPDIR_TEST/events"
LOG="$TMPDIR_TEST/tam-pane.log"
XDG_RUNTIME_DIR="$TMPDIR_TEST/run1"
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"

cat >"$CFG" <<EOF
tp.on("startup", function()
	tp.lock{"$LOCKER", "--ready-file", "$READY", "--pid-file", "$PIDFILE",
		"--event-file", "$EVENTS", "--blank-after-ms", "150"}
end)
EOF

XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" \
WLR_BACKENDS=headless \
WLR_RENDERER=pixman \
WLR_HEADLESS_OUTPUTS=2 \
WAYLAND_DEBUG=client \
"$TAM_PANE" -c "$CFG" >"$LOG" 2>&1 &
TP_PID=$!

# 1. tam-hide receives ext_session_lock_v1.locked.
until_true grep -q '^LOCKED$' "$READY" || fail "locker did not report LOCKED" "$LOG"
grep -q "session locked" "$LOG" || fail "tam-pane did not log 'session locked'" "$LOG"
# The locker asks for an idle notification (case 2 checks that it does not).
grep -q 'idle_notifier_v1.*get_.*idle_notification' "$LOG" ||
	fail "the locker's requests are not in the log" "$LOG"

# 2. Idle blanking, and POWER_OFF confirmed by the compositor on both outputs.
until_true powered_off || fail "expected BLANKED and 2x POWER_OFF" "$EVENTS"

# 3. Terminate the locker with SIGTERM while blanked and verify fail-closed behavior.
LOCKER_PID=$(cat "$PIDFILE" 2>/dev/null || true)
if [ -z "$LOCKER_PID" ]; then
	echo "FAIL: locker did not write pid file" >&2
	cat "$LOG" >&2
	exit 1
fi

kill -TERM "$LOCKER_PID"
until_true locked_alone || fail "the session did not stay locked after locker SIGTERM" "$LOG"

kill "$TP_PID" 2>/dev/null || true
wait "$TP_PID" 2>/dev/null || true
TP_PID=""

# --- Case 2: --blank-after-ms 0 disables blanking cleanly ---
CFG2="$TMPDIR_TEST/init2.lua"
READY2="$TMPDIR_TEST/ready2"
EVENTS2="$TMPDIR_TEST/events2"
LOG2="$TMPDIR_TEST/tam-pane2.log"
XDG_RUNTIME_DIR2="$TMPDIR_TEST/run2"
mkdir -p "$XDG_RUNTIME_DIR2"
chmod 700 "$XDG_RUNTIME_DIR2"

cat >"$CFG2" <<EOF
tp.on("startup", function()
	tp.lock{"$LOCKER", "--ready-file", "$READY2",
		"--event-file", "$EVENTS2", "--blank-after-ms", "0"}
end)
EOF

XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR2" \
WLR_BACKENDS=headless \
WLR_RENDERER=pixman \
WLR_HEADLESS_OUTPUTS=2 \
WAYLAND_DEBUG=client \
"$TAM_PANE" -c "$CFG2" >"$LOG2" 2>&1 &
TP_PID=$!

until_true grep -q '^LOCKED$' "$READY2" ||
	fail "locker (--blank-after-ms 0) did not report LOCKED" "$LOG2"
# The request for idle notifications goes out before LOCKED is written, so
# its absence now is final.
if grep -q 'get_.*idle_notification' "$LOG2"; then
	fail "--blank-after-ms 0 still asked for idle notifications" "$LOG2"
fi

kill "$TP_PID" 2>/dev/null || true
wait "$TP_PID" 2>/dev/null || true
TP_PID=""

# --- Case 3: Production build/tam-hide --ready-fd lock confirmation ---
CFG3="$TMPDIR_TEST/init3.lua"
READY3="$TMPDIR_TEST/ready3"
LOG3="$TMPDIR_TEST/tam-pane3.log"
WRAP3="$TMPDIR_TEST/run-prod.sh"
XDG_RUNTIME_DIR3="$TMPDIR_TEST/run3"
mkdir -p "$XDG_RUNTIME_DIR3"
chmod 700 "$XDG_RUNTIME_DIR3"

cat >"$WRAP3" <<EOF
#!/bin/sh
exec "$PROD_LOCKER" --blank-after 0 --ready-fd 3 3>"$READY3"
EOF
chmod +x "$WRAP3"

cat >"$CFG3" <<EOF
tp.on("startup", function()
	tp.lock{"$WRAP3"}
end)
EOF

XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR3" \
WLR_BACKENDS=headless \
WLR_RENDERER=pixman \
WLR_HEADLESS_OUTPUTS=2 \
WAYLAND_DEBUG=client \
"$TAM_PANE" -c "$CFG3" >"$LOG3" 2>&1 &
TP_PID=$!

until_true grep -q '^LOCKED$' "$READY3" ||
	fail "production tam-hide --ready-fd 3 did not report LOCKED" "$LOG3"

echo "PASS: test_tam_pane_headless (2 outputs, WAYLAND_SOCKET lock, idle blanking 2x POWER_OFF, disabled-blank mode, fail-closed SIGTERM, prod --ready-fd)"
