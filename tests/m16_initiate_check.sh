#!/usr/bin/env bash
# M16 check: a pairing and a connection that the PC starts (docs/protocol.md 2.3b). A viewer in listening mode (`pdisp-view - PORT`) is the device; pdisp
# plays the PC's user (pair-device, connect-device, and the answer to the confirm dialog):
#   - connecting to a device that is not paired is refused by the PC before it asks the device anything
#   - a pairing: the device accepts, the PC's user confirms the code (a no stores nothing, a yes stores the key on both sides); no session, no monitor
#   - a connection to the paired device: the device accepts, and it streams without the PC's user being asked again
#   - the state says what the connection is doing
#   - removing the device that is connected (forgetting it) ends its session and tells it to forget the PC too (FORGET)
# Needs niri, jq, a free evdi device and a VAAPI HEVC encoder (the connection case). Exits 77 (meson: skipped) otherwise.
# usage: m16_initiate_check.sh <pdispd> <pdisp-view> <pdisp-ctl> [artifact-dir]
set -u
daemon=$1; viewer=$2; ctl=$3
art=${4:-$(mktemp -d)}; mkdir -p "$art"; rm -rf "${art:?}"/*
skip() { echo "SKIP: $*"; exit 77; }
command -v niri >/dev/null 2>&1 && command -v jq >/dev/null 2>&1 || skip "niri or jq missing"
niri msg --json outputs >/dev/null 2>&1 || skip "no running niri session"
PORT=${PDISP_TEST_PORT:-24130}; DEVPORT=$((PORT + 1))
sock=$(mktemp -u /tmp/pdisp-ctl-XXXXXX.sock) # a short path: Unix socket paths are limited to 107 characters
dpid=; vpid=; wpid=
cleanup() { for p in $wpid $vpid $dpid; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; wait 2>/dev/null; rm -f "$sock"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; echo "--- daemon:"; grep -v '^\[libevdi\|^libva' "$art/daemon.log" 2>/dev/null | tail -12; echo "--- viewer:"; tail -6 "$art/viewer.log" 2>/dev/null; exit 1; }
mkdir -p "$art/pc" "$art/dev"; chmod 700 "$art/pc" "$art/dev"
C() { "$ctl" -s "$sock" "$@"; }
state() { C status; }
initiate_text() { state | jq -r '.initiate // ""'; }
wait_for() { local i=0 n=$(( ${2:-10} * 5 )); while [ $i -lt $n ]; do eval "$1" >/dev/null 2>&1 && return 0; sleep 0.2; i=$((i + 1)); done; return 1; }

# -P ask: the PC's user is asked. -Q ask is the default too, but a connection the PC starts is not asked of the PC's user again.
"$daemon" -C "$sock" -K "$art/pc" -P ask -p "$PORT" -t PDISPINIT -n pdisp-test -g 5 -M -D 1 >"$art/daemon.log" 2>&1 &
dpid=$!
i=0; while [ $i -lt 50 ] && ! [ -S "$sock" ]; do
	kill -0 "$dpid" 2>/dev/null || { wait "$dpid"; [ $? = 3 ] && skip "no free evdi device"; fail "daemon exited early"; }
	sleep 0.2; i=$((i + 1)); done
[ -S "$sock" ] || fail "no control socket"
start_device() { # start_device <viewer args...>: the viewer listens; waits until it does
	timeout 90 "$viewer" - "$DEVPORT" -i "$art/dev" "$@" >"$art/viewer.log" 2>&1 &
	vpid=$!
	wait_for "grep -q '^LISTENING' '$art/viewer.log'" 8 || fail "the viewer did not start listening"
}
# a fresh watcher on a fresh file for each case: truncating a file a running watcher writes to leaves its write position behind
start_watch() { [ -n "$wpid" ] && { kill "$wpid" 2>/dev/null; wait "$wpid" 2>/dev/null; }; C pairing 80 >"$1" 2>&1 & wpid=$!; sleep 0.5; }
wait_viewer() { local i=0; while [ $i -lt 150 ] && kill -0 "$vpid" 2>/dev/null; do sleep 0.2; i=$((i + 1)); done; wait "$vpid" 2>/dev/null; vrc=$?; vpid=; }

# 1. a device that is not paired cannot be connected to: the PC refuses before it asks the device anything
start_device
C connect-device "127.0.0.1:$DEVPORT" | jq -e '.ok == true' >/dev/null || fail "connect-device was not accepted"
wait_for "initiate_text | grep -q 'not paired with this PC'" 10 || fail "the PC did not refuse an unpaired device: '$(initiate_text)'"
wait_viewer
grep -q '^INTENT' "$art/viewer.log" && fail "the device was asked although it is not paired"
echo "ok 1: a connection to an unpaired device is refused by the PC ('$(initiate_text)')"

# 2. a pairing the PC's user refuses stores nothing
start_watch "$art/pairing2.out"
start_device
C pair-device "127.0.0.1:$DEVPORT" | jq -e '.ok == true' >/dev/null || fail "pair-device was not accepted"
wait_for "grep -q '\"event\":\"pairing\"' '$art/pairing2.out'" 10 || fail "the PC's user was not asked to confirm the code"
req=$(grep '"event":"pairing"' "$art/pairing2.out" | head -1)
[ "$(echo "$req" | jq -r .kind)" = pair ] || fail "the question was not a pairing: $req"
dcode=$(sed -n 's/^INTENT pair code=\([0-9]*\)$/\1/p' "$art/viewer.log" | head -1)
[ "$(echo "$req" | jq -r .code)" = "$dcode" ] && [ -n "$dcode" ] || fail "the codes differ: PC '$(echo "$req" | jq -r .code)', device '$dcode'"
C answer "$(echo "$req" | jq -r .id)" deny >/dev/null || fail "answer deny failed"
wait_viewer
[ "$vrc" != 0 ] || fail "a refused pairing paired the device"
C devices | jq -e '.devices | length == 0' >/dev/null || fail "a refused pairing stored the key"
echo "ok 2: the pairing needs the PC's user: the codes match, and a no stores nothing"

# 3. a pairing the PC's user accepts stores the key on both sides, with no session and no monitor
start_watch "$art/pairing3.out"
start_device
C pair-device "127.0.0.1:$DEVPORT" | jq -e '.ok == true' >/dev/null || fail "pair-device was not accepted"
wait_for "grep -q '\"event\":\"pairing\"' '$art/pairing3.out'" 10 || fail "the PC's user was not asked again"
req=$(grep '"event":"pairing"' "$art/pairing3.out" | head -1)
C answer "$(echo "$req" | jq -r .id)" always >/dev/null || fail "answer always failed"
wait_viewer
[ "$vrc" = 0 ] && grep -q '^PAIRED' "$art/viewer.log" || fail "the device was not paired (viewer exit $vrc)"
C devices | jq -e '.devices | length == 1' >/dev/null || fail "the PC did not store the key"
[ -s "$art/dev/known_pcs" ] || fail "the device did not store the PC's key"
state | jq -e '.session == null and .monitor == null' >/dev/null || fail "a pairing made a session or a monitor: $(state)"
echo "ok 3: paired from the PC: both keys stored, no session, no monitor ('$(initiate_text)')"

# 4. a connection to the paired device: the device accepts, it streams, and the PC's user is not asked again
start_watch "$art/pairing4.out"
start_device -S 12
C connect-device "127.0.0.1:$DEVPORT" | jq -e '.ok == true' >/dev/null || fail "connect-device was not accepted"
wait_for "state | jq -e '.session != null and .session.fps > 0 and .monitor != null'" 25 || fail "no stream after connect-device: $(state)"
grep -q '"event":"pairing"' "$art/pairing4.out" && fail "the PC's user was asked although they started the connection"
state | jq -e '.session.device == "pdisp-view"' >/dev/null || fail "the session is not the device's: $(state)"
echo "ok 4: connected from the PC: streaming, and the PC's user was not asked again"

# 5. while a device is connected, another connection is not started
C connect-device "127.0.0.1:$DEVPORT" | jq -e '.ok == false' >/dev/null || fail "a second connection was started while a device was connected"
echo "ok 5: one connection at a time"

# 6. removing the device that is connected (the PC forgets it) ends its session and tells it to forget the PC: FORGET, then the session ends
fp=$(C devices | jq -r '.devices[0].fingerprint')
C remove "$(echo "$fp" | cut -c1-9)" | jq -e '.removed == 1' >/dev/null || fail "the connected device was not removed"
wait_for "state | jq -e '.session == null'" 10 || fail "removing the connected device did not end its session: $(state)"
wait_viewer
grep -q "the PC forgot this device" "$art/viewer.log" || fail "the device was not told that the PC forgot it"
[ "$(grep -c '^[0-9a-f]\{64\}' "$art/dev/known_pcs" 2>/dev/null)" = 0 ] || fail "the device kept the PC's key"
C devices | jq -e '.devices | length == 0' >/dev/null || fail "the PC still lists the device"
echo "ok 6: forgetting a connected device ends its session, and it forgets the PC too"
echo "PASS: pairing and connecting that the PC starts"
