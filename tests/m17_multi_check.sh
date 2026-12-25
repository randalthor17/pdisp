#!/usr/bin/env bash
# M17 check: one daemon serves several devices at once (pdispd -D 2, docs/lifecycle.md). Scripted viewers stand in for the phones:
#   1. two devices stream together: two sessions in the control state, each with its own virtual monitor, and log lines tagged per device
#   2. a third device is refused (REJECT 3) while both slots are in use
#   3. Disconnect with an id ends that device only (CLOSE reason 4); the other keeps streaming
#   4. a device whose link is lost keeps its monitor for the grace period, and the same device coming back gets that monitor again
# No window is opened and the compositor is not touched. Needs two free evdi devices and a VAAPI HEVC encoder. Exits 77 (meson: skipped) otherwise.
# usage: m17_multi_check.sh <pdispd> <pdisp-view> <pdisp-ctl> [artifact-dir]
set -u
daemon=$1; viewer=$2; ctl=$3
art=${4:-$(mktemp -d)}; mkdir -p "$art"; rm -rf "${art:?}"/*
skip() { echo "SKIP: $*"; exit 77; }
command -v jq >/dev/null || skip "jq is not installed"
PORT=${PDISP_TEST_PORT:-24127}
sock=$(mktemp -u /tmp/pdisp-ctl-XXXXXX.sock)
dpid=; va=; vb=; vc=
kill_tree() { [ -n "$1" ] && { pkill -9 -P "$1" 2>/dev/null; kill -9 "$1" 2>/dev/null; }; }
cleanup() { kill_tree "$va"; kill_tree "$vb"; kill_tree "$vc"; kill_tree "$dpid"; wait 2>/dev/null; rm -f "$sock"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; echo "--- daemon:"; grep -v '^\[libevdi\|^libva' "$art/daemon.log" 2>/dev/null | tail -14; for v in a b c; do echo "--- viewer $v:"; tail -5 "$art/viewer-$v.log" 2>/dev/null; done; exit 1; }
mkdir -p "$art/pc"; chmod 700 "$art/pc"
sessions() { "$ctl" -s "$sock" status 2>/dev/null | jq -c "$1"; }

"$daemon" -C "$sock" -K "$art/pc" -P accept -p "$PORT" -D 2 -g 20 >"$art/daemon.log" 2>&1 &
dpid=$!
i=0; while [ $i -lt 50 ] && ! [ -S "$sock" ]; do kill -0 "$dpid" 2>/dev/null || fail "the daemon exited early"; sleep 0.2; i=$((i + 1)); done
[ -S "$sock" ] || fail "no control socket"

# start_viewer <letter> <width> <height> [run seconds]: a device with its own identity, up to the first packet
start_viewer() {
	local l=$1 w=$2 h=$3 secs=${4:-90}
	timeout 120 "$viewer" 127.0.0.1 "$PORT" -i "$art/phone-$l" -W "$w" -H "$h" -S "$secs" >"$art/viewer-$l.log" 2>&1 &
	eval "v$l=$!"
	local pid; eval "pid=\$v$l"
	local k=0; while [ $k -lt 75 ] && ! grep -q "first packet from the daemon" "$art/viewer-$l.log"; do
		kill -0 "$pid" 2>/dev/null || return 1; sleep 0.2; k=$((k + 1)); done
	grep -q "first packet from the daemon" "$art/viewer-$l.log"
}

echo "-- 1. two devices stream together"
start_viewer a 2304 1440 || fail "the first device did not stream"
if ! start_viewer b 1080 2264; then
	grep -q "no free evdi device\|rejected (3)" "$art/viewer-b.log" "$art/daemon.log" && skip "needs two free evdi devices"
	fail "the second device did not stream"
fi
n=$(sessions '[.sessions[]|select(.connected)]|length')
[ "$n" = "2" ] || fail "expected 2 connected sessions in the state, got '$n'"
c=$(sessions '[.sessions[].monitor.connector]|unique|length')
[ "$c" = "2" ] || fail "the two devices share a monitor ($c connectors)"
grep -q "#1" "$art/daemon.log" && grep -q "#2" "$art/daemon.log" || fail "the log lines do not say which device they are about"
echo "   ok: two sessions, two monitors"

echo "-- 2. a third device is refused while both slots are in use"
start_viewer c 1920 1080 20 && fail "a third device streamed"
kill -0 "$vc" 2>/dev/null && { kill_tree "$vc"; }
wait "$vc" 2>/dev/null; vc=
grep -q "rejected (3)" "$art/viewer-c.log" || fail "the third device was not refused with reason 3"
echo "   ok"

echo "-- 3. Disconnect with an id ends one device only"
id_a=$(sessions '[.sessions[]|select(.connected and .width==2304)][0].id')
[ -n "$id_a" ] && [ "$id_a" != "null" ] || fail "no session of the first device in the state"
"$ctl" -s "$sock" disconnect "$id_a" >/dev/null 2>&1 || fail "pdisp disconnect $id_a failed"
i=0; while [ $i -lt 50 ] && kill -0 "$va" 2>/dev/null; do sleep 0.2; i=$((i + 1)); done
kill -0 "$va" 2>/dev/null && fail "the first device was still running 10 s after its Disconnect"
wait "$va" 2>/dev/null; va=
grep -q "closed the session: reason 4" "$art/viewer-a.log" || fail "the first device did not get CLOSE reason 4"
kill -0 "$vb" 2>/dev/null || fail "the second device ended with the first"
n=$(sessions '[.sessions[]|select(.connected)]|length')
[ "$n" = "1" ] || fail "expected 1 connected session after the Disconnect, got '$n'"
echo "   ok: one left"

echo "-- 4. a lost device keeps its monitor, and the same device gets it back"
kill_tree "$vb"; wait "$vb" 2>/dev/null; vb=
i=0; while [ $i -lt 50 ]; do
	[ "$(sessions '[.sessions[]|select(.connected|not)|select(.monitor.grace)]|length')" = "1" ] && break; sleep 0.2; i=$((i + 1)); done
[ "$(sessions '[.sessions[]|select(.connected|not)|select(.monitor.grace)]|length')" = "1" ] || fail "the lost device's monitor was not kept"
start_viewer b 1080 2264 || fail "the device did not stream again"
grep -q "is still there: reusing it" "$art/daemon.log" || fail "the returning device did not get its monitor back"
n=$(sessions '[.sessions[]|select(.connected)]|length')
[ "$n" = "1" ] || fail "expected 1 connected session after the return, got '$n'"
echo "   ok"
echo "PASS: several devices at once: two streams, a third refused, one Disconnect, a lost device's monitor kept and handed back"
