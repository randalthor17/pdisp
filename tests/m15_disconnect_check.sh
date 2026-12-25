#!/usr/bin/env bash
# M15 check: how the PC ends a session tells the phone whether to come back (docs/protocol.md, CLOSE; docs/lifecycle.md). A scripted viewer
# stands in for the phone and logs what an app would do with the reason it receives:
#   - Disconnect on the PC (the control socket): CLOSE reason 4, the app does not retry
#   - the daemon stopped with Ctrl-C (SIGINT): reason 4, the app does not retry
#   - the daemon stopped by the system (SIGTERM, which a stop and a restart both are): reason 5, the app retries for up to 60 s
#   - the daemon killed (SIGKILL, a crash): no CLOSE at all, the viewer sees the control connection vanish (a lost link: the app retries)
# No window is opened and the compositor is not touched; the virtual output exists for the length of each case. Needs a free evdi device and a
# VAAPI HEVC encoder. Exits 77 (meson: skipped) otherwise.
# usage: m15_disconnect_check.sh <pdispd> <pdisp-view> <pdisp-ctl> [artifact-dir]
set -u
daemon=$1; viewer=$2; ctl=$3
art=${4:-$(mktemp -d)}; mkdir -p "$art"; rm -rf "${art:?}"/*
skip() { echo "SKIP: $*"; exit 77; }
PORT=${PDISP_TEST_PORT:-24125}
sock=$(mktemp -u /tmp/pdisp-ctl-XXXXXX.sock) # a short path: Unix socket paths are limited to 107 characters
dpid=; vpid=
kill_tree() { [ -n "$1" ] && { pkill -9 -P "$1" 2>/dev/null; kill -9 "$1" 2>/dev/null; }; } # the daemon forks one child per session: both go
cleanup() { kill_tree "$vpid"; kill_tree "$dpid"; wait 2>/dev/null; rm -f "$sock"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; echo "--- daemon:"; grep -v '^\[libevdi\|^libva' "$art/daemon.log" 2>/dev/null | tail -12; echo "--- viewer:"; tail -8 "$art/viewer.log" 2>/dev/null; exit 1; }
mkdir -p "$art/pc"; chmod 700 "$art/pc"

# start_case <name>: a fresh daemon and a viewer that is streaming (it has seen the daemon's first packet)
start_case() {
	rm -f "$sock"
	"$daemon" -C "$sock" -K "$art/pc" -P accept -p "$PORT" -t PDISPEND -n pdisp-test -g 5 >"$art/daemon.log" 2>&1 &
	dpid=$!
	local i=0; while [ $i -lt 50 ] && ! [ -S "$sock" ]; do
		kill -0 "$dpid" 2>/dev/null || { wait "$dpid"; [ $? = 3 ] && skip "no free evdi device"; fail "daemon exited early"; }
		sleep 0.2; i=$((i + 1)); done
	[ -S "$sock" ] || fail "no control socket"
	timeout 60 "$viewer" 127.0.0.1 "$PORT" -i "$art/phone" -S 40 >"$art/viewer.log" 2>&1 &
	vpid=$!
	i=0; while [ $i -lt 75 ] && ! grep -q "first packet from the daemon" "$art/viewer.log"; do
		if ! kill -0 "$vpid" 2>/dev/null; then
			# the daemon opens evdi and the encoder when a device connects, not at start (as m14 checks)
			grep -q "no free evdi\|cannot open a hevc encoder" "$art/daemon.log" && skip "no VAAPI HEVC encoder or no evdi device"
			fail "$1: the viewer exited before streaming"
		fi
		sleep 0.2; i=$((i + 1)); done
	grep -q "first packet from the daemon" "$art/viewer.log" || fail "$1: the stream never started"
}
# wait_viewer <name>: the viewer ends because the session did
wait_viewer() {
	local i=0; while [ $i -lt 100 ] && kill -0 "$vpid" 2>/dev/null; do sleep 0.2; i=$((i + 1)); done
	kill -0 "$vpid" 2>/dev/null && fail "$1: the viewer was still running 20 s after the session ended"
	wait "$vpid" 2>/dev/null; vpid=
}
stop_daemon() { kill_tree "$dpid"; wait "$dpid" 2>/dev/null; dpid=; sleep 0.5; }

echo "-- 1. Disconnect on the PC: reason 4, no retry"
start_case disconnect
"$ctl" -s "$sock" disconnect >/dev/null 2>&1 || fail "pdisp disconnect failed"
wait_viewer disconnect
grep -q "closed the session: reason 4, an app would not retry" "$art/viewer.log" || fail "Disconnect on the PC did not send CLOSE reason 4"
echo "   ok"; stop_daemon

echo "-- 2. Ctrl-C on the daemon: reason 4, no retry"
start_case sigint
kill -INT "$dpid"
wait_viewer sigint
grep -q "closed the session: reason 4, an app would not retry" "$art/viewer.log" || fail "SIGINT did not send CLOSE reason 4"
echo "   ok"; stop_daemon

echo "-- 3. SIGTERM (stop or restart by the system): reason 5, retry for a while"
start_case sigterm
kill -TERM "$dpid"
wait_viewer sigterm
grep -q "closed the session: reason 5, an app would retry for up to 60 s" "$art/viewer.log" || fail "SIGTERM did not send CLOSE reason 5"
echo "   ok"; stop_daemon

echo "-- 4. the daemon dies (SIGKILL): no goodbye, a lost link"
start_case sigkill
kill_tree "$dpid"; wait "$dpid" 2>/dev/null; dpid=
wait_viewer sigkill
grep -q "closed the session" "$art/viewer.log" && fail "a killed daemon cannot have sent CLOSE"
grep -q "control connection closed" "$art/viewer.log" || fail "the viewer did not notice the vanished connection"
echo "   ok"
echo "PASS: the PC says why a session ended: user (4), going away (5), or nothing when it died"
