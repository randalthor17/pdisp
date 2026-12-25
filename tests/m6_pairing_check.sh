#!/usr/bin/env bash
# M6 check: pairing, connecting and encryption through the real daemon and the desktop test client (the phone's stand-in). Pairing (the one-time trust
# step, `pdisp-view -P`) and connecting (a session with a paired device) are two steps, and the PC's user is asked for each, every time (docs/protocol.md 2.3).
#   - an unknown device that tries to connect is told to pair first (REJECT 7) when the daemon does not accept everything, and nothing is stored
#   - a device pairs with the pairing step alone: no session, no monitor, and the key is remembered; the pairing prompt's n and y behave
#   - a paired device connects, and the connection prompt is asked every time (n refuses with REJECT 8, o and y let it in, and neither stores anything)
#   - a different key is rejected; the pairing code both sides show is the same
#   - plain clients and a secure client against an insecure daemon fail; the daemon survives strangers
#   - a world-readable identity file is refused
# Needs niri, a free evdi device and a VAAPI HEVC encoder (the streaming cases). Exits 77 (meson: skipped) otherwise.
# usage: m6_pairing_check.sh <pdispd> <pdisp-view> [artifact-dir] [pdisp]
set -u
daemon=$1; viewer=$2
art=${3:-$(mktemp -d)}; keys=${4:-}; mkdir -p "$art"; rm -rf "$art"/*
skip() { echo "SKIP: $*"; exit 77; }
command -v niri >/dev/null 2>&1 || skip "niri not installed"
niri msg --json outputs >/dev/null 2>&1 || skip "no running niri session"

PORT=${PDISP_TEST_PORT:-24116}
sock=$(mktemp -u /tmp/pdisp-m6-XXXXXX.sock) # its own control socket: the default one is the user's, and an open GUI there answers (or ignores) the pairing questions
dpid=
cleanup() { [ -n "$dpid" ] && kill "$dpid" 2>/dev/null; wait 2>/dev/null; rm -f "$sock"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; echo "--- daemon:"; grep -v '^\[libevdi\|^libva' "$art/daemon.log" 2>/dev/null | tail -12; echo "--- viewer:"; tail -8 "$art/viewer.log" 2>/dev/null; exit 1; }
rm -rf "$art/pc" "$art/phoneA" "$art/phoneB"; mkdir -p "$art/pc" "$art/phoneA" "$art/phoneB"; chmod 700 "$art/pc"

start_daemon() { # start_daemon <mode> [extra args...]; the daemon serves one session and exits (-o) unless asked otherwise
	local mode=$1; shift
	"$daemon" -C "$sock" -p "$PORT" -K "$art/pc" -P "$mode" "$@" >"$art/daemon.log" 2>&1 &
	dpid=$!
	local i=0; while [ $i -lt 40 ] && ! grep -q "listening on port" "$art/daemon.log"; do
		kill -0 "$dpid" 2>/dev/null || { wait "$dpid"; [ $? = 3 ] && skip "no free evdi device"; fail "daemon exited early"; }
		sleep 0.25; i=$((i + 1)); done
}
run_viewer() { # run_viewer <identity dir> [extra args...]; prints the exit status in $vrc
	local id=$1; shift
	timeout 40 "$viewer" 127.0.0.1 "$PORT" -i "$id" -S 3 "$@" >"$art/viewer.log" 2>&1
	vrc=$?
}
stop_daemon() { [ -n "$dpid" ] && { kill "$dpid" 2>/dev/null; wait "$dpid" 2>/dev/null; }; dpid=; }
streams() { grep -q '^VIEW' "$art/viewer.log" && [ "$(sed -n 's/^VIEW .* decoded=\([0-9]*\) .*/\1/p' "$art/viewer.log")" -ge 1 ]; }
nkeys() { [ -f "$art/pc/authorized_keys" ] && grep -c '^[0-9a-f]\{64\}' "$art/pc/authorized_keys" || echo 0; }
viewer_code() { sed -n 's/^PAIRING code=\([0-9]*\) .*/\1/p' "$art/viewer.log" | head -1; }
daemon_code() { sed -n 's/.*pairing code \([0-9]*\).*/\1/p' "$art/daemon.log" | head -1; }

# 1. unknown device, daemon denies: rejected, nothing stored, and the daemon did not start a stream
start_daemon deny -o
run_viewer "$art/phoneA"
[ "$vrc" = 5 ] || fail "an unknown device was not rejected (viewer exit $vrc)"
grep -q "rejected (7)" "$art/viewer.log" || fail "the viewer was not told to pair first (REJECT 7)"
[ "$(nkeys)" = 0 ] || fail "a rejected device was stored"
grep -q "virtual output" "$art/daemon.log" && fail "the daemon built a monitor for an unauthorised device"
stop_daemon
echo "ok 1: unknown device told to pair first, nothing stored"

# 2. the first connection is approved (accept mode): it streams, the key is stored, both sides showed the same code
start_daemon accept -o
run_viewer "$art/phoneA"
[ "$vrc" = 0 ] || fail "the approved device failed (exit $vrc)"
streams || fail "no video after pairing"
[ "$(nkeys)" = 1 ] || fail "the key was not stored ($(nkeys) keys)"
[ -n "$(viewer_code)" ] && [ "$(viewer_code)" = "$(daemon_code)" ] || fail "the pairing codes differ: phone '$(viewer_code)', PC '$(daemon_code)'"
grep -q "new_pc=1" "$art/viewer.log" || fail "the viewer should have reported a PC it had not paired before"
grep -q "auth_drops=0" "$art/viewer.log" || fail "datagrams were dropped as unauthentic in a normal run"
stop_daemon
echo "ok 2: approved, streamed, stored, codes match ($(viewer_code))"

# 3. the paired key reconnects, with the connection prompt switched off (-Q accept), although the daemon now denies every new pairing
start_daemon deny -Q accept -o
run_viewer "$art/phoneA"
[ "$vrc" = 0 ] || fail "the paired device could not reconnect (exit $vrc)"
streams || fail "no video on reconnect"
grep -q "accepting the connection of" "$art/daemon.log" || fail "the daemon did not recognise the device"
grep -q "new_pc=0" "$art/viewer.log" || fail "the viewer forgot the PC"
stop_daemon
echo "ok 3: paired device reconnected (connection prompt off)"

# 4. a different key is rejected
start_daemon deny -Q accept -o
run_viewer "$art/phoneB"
[ "$vrc" = 5 ] || fail "an unauthorised second device was not rejected (exit $vrc)"
[ "$(nkeys)" = 1 ] || fail "key count changed"
stop_daemon
echo "ok 4: another key rejected"

# 5. the pairing prompt (the pairing step alone, `pdisp-view -P`): answering n and y. "This time only" is not an answer to pairing, so o does not pair.
stop_daemon
ask() { # ask <answer> [-Q mode] [viewer args]: a daemon with that answer on stdin, and the viewer against it
	local ans=$1 qmode=$2; shift 2
	"$daemon" -C "$sock" -p "$PORT" -K "$art/pc" -P ask -Q "$qmode" -o < <(sleep 3; echo "$ans") >"$art/daemon.log" 2>&1 &
	dpid=$!
	local i=0; while [ $i -lt 40 ] && ! grep -q "listening on port" "$art/daemon.log"; do sleep 0.25; i=$((i + 1)); done
	run_viewer "$art/phoneB" "$@"
	stop_daemon
}
ask n deny -P
[ "$vrc" = 5 ] && grep -q "rejected (5)" "$art/viewer.log" || fail "answering n did not refuse the pairing (exit $vrc)"
grep -q "PAIRING_REQUIRED" "$art/viewer.log" || fail "the viewer was not told to wait for approval"
[ "$(viewer_code)" = "$(daemon_code)" ] || fail "ask: the codes differ"
[ "$(nkeys)" = 1 ] || fail "a refused pairing stored the key"
grep -q "virtual output" "$art/daemon.log" && fail "a pairing made a monitor"
ask o deny -P
[ "$vrc" = 5 ] || fail "answering o (this time only) paired the device (exit $vrc)"
[ "$(nkeys)" = 1 ] || fail "'this time only' stored the key"
ask y deny -P
[ "$vrc" = 0 ] && grep -q "^PAIRED" "$art/viewer.log" || fail "answering y did not pair the device (exit $vrc)"
[ "$(nkeys)" = 2 ] || fail "'yes' did not store the key"
grep -q "virtual output" "$art/daemon.log" && fail "a pairing made a monitor"
streams && fail "a pairing started a stream"
echo "ok 5: the pairing prompt's n / o / y: only y pairs, and a pairing makes no session and no monitor"

# 5a. the connection prompt, asked every time: n refuses (REJECT 8), o and y let it in, nothing is stored, and the next connection is asked again
ask n ask
[ "$vrc" = 5 ] && grep -q "rejected (8)" "$art/viewer.log" || fail "answering n to the connection prompt did not refuse it (exit $vrc)"
grep -q "CONNECT_PENDING" "$art/viewer.log" || fail "the viewer was not told the PC is asking"
ask o ask
[ "$vrc" = 0 ] && streams || fail "answering o to the connection prompt did not let it in (exit $vrc)"
ask y ask
[ "$vrc" = 0 ] && streams || fail "answering y to the connection prompt did not let it in (exit $vrc)"
[ "$(nkeys)" = 2 ] || fail "a connection answer changed the paired devices"
ask n ask
[ "$vrc" = 5 ] && grep -q "rejected (8)" "$art/viewer.log" || fail "the connection was not asked again (a former yes must not be remembered)"
echo "ok 5a: the connection prompt is asked every time"

# 5b. the prompt command (-A), as the systemd service uses it: exit 1 denies, 0 allows (pairing: for good; a connection: this once), 2 is "this time only" (it allows a
# connection and does not pair); it sees the kind (pair or connect), the peer's name, key and code
mkdir -p "$art/phoneC"
ask_cmd() { # ask_cmd <shell command> <-Q mode> [viewer args]
	local cmd=$1 qmode=$2; shift 2
	"$daemon" -C "$sock" -p "$PORT" -K "$art/pc" -P ask -Q "$qmode" -A "$cmd" -o </dev/null >"$art/daemon.log" 2>&1 &
	dpid=$!
	local i=0; while [ $i -lt 40 ] && ! grep -q "listening on port" "$art/daemon.log"; do sleep 0.25; i=$((i + 1)); done
	run_viewer "$art/phoneC" "$@"
	stop_daemon
}
ask_cmd "echo \"\$PDISP_PEER_NAME \$PDISP_PAIR_CODE \$PDISP_PEER_KEY \$PDISP_ASK_KIND\" > \"$art/prompt.env\"; exit 1" deny -P
[ "$vrc" = 5 ] && grep -q "rejected (5)" "$art/viewer.log" || fail "-A: exit 1 did not refuse the pairing (exit $vrc)"
[ "$(awk '{print $2}' "$art/prompt.env")" = "$(viewer_code)" ] || fail "-A: the command saw code '$(awk '{print $2}' "$art/prompt.env")', the device shows '$(viewer_code)'"
[ -n "$(awk '{print $1}' "$art/prompt.env")" ] && [ "$(awk '{print length($3)}' "$art/prompt.env")" -ge 16 ] || fail "-A: the command did not get the name and the key"
[ "$(awk '{print $4}' "$art/prompt.env")" = pair ] || fail "-A: the command was not told this is a pairing (kind '$(awk '{print $4}' "$art/prompt.env")')"
[ "$(nkeys)" = 2 ] || fail "-A: a refused pairing stored the key"
ask_cmd "exit 2" deny -P
[ "$vrc" = 5 ] && [ "$(nkeys)" = 2 ] || fail "-A: exit 2 ('this time only') paired the device (exit $vrc)"
ask_cmd "exit 0" deny -P
[ "$vrc" = 0 ] && grep -q "^PAIRED" "$art/viewer.log" && [ "$(nkeys)" = 3 ] || fail "-A: exit 0 did not pair the device (exit $vrc, $(nkeys) keys)"
ask_cmd "echo \"\$PDISP_ASK_KIND\" > \"$art/prompt.env\"; exit 1" ask
[ "$vrc" = 5 ] && grep -q "rejected (8)" "$art/viewer.log" || fail "-A: exit 1 did not refuse the connection (exit $vrc)"
[ "$(cat "$art/prompt.env")" = connect ] || fail "-A: the command was not told this is a connection"
ask_cmd "exit 2" ask
[ "$vrc" = 0 ] && streams || fail "-A: exit 2 did not let the connection in (exit $vrc)"
echo "ok 5b: the prompt command (-A): the kind, the name, key and code; exit 1 refuses, 0 pairs, 2 lets one connection in and pairs nothing"

# 6. a stranger cannot take the daemon down: a plain client fails, a secure one still works afterwards
start_daemon deny -Q accept
run_viewer "$art/phoneA" -I
[ "$vrc" != 0 ] || fail "a plain client got a session from a secure daemon"
kill -0 "$dpid" 2>/dev/null || fail "the daemon exited after a stranger"
timeout 3 bash -c "exec 3<>/dev/tcp/127.0.0.1/$PORT; sleep 1" 2>/dev/null # connects, says nothing, hangs up
kill -0 "$dpid" 2>/dev/null || fail "the daemon exited after a silent connection"
run_viewer "$art/phoneA"
[ "$vrc" = 0 ] && streams || fail "the daemon did not serve an authorised device after the strangers (exit $vrc)"
grep -q "failed the handshake" "$art/daemon.log" || fail "the daemon did not log the failed handshake"
stop_daemon
echo "ok 6: plain and silent strangers did not stop the daemon"

# 7. a secure client against a daemon running without security
start_daemon accept -o -I
run_viewer "$art/phoneA"
[ "$vrc" = 4 ] || fail "a secure client did not notice the insecure daemon (exit $vrc)"
stop_daemon
echo "ok 7: insecure daemon detected by a secure client"

# 9. revoking: list and remove with the tool; the removed device is refused at once, the other one still works
if [ -n "$keys" ]; then
	"$keys" keys -K "$art/pc" list >"$art/list.txt" 2>&1 || fail "pdisp keys list failed"
	[ "$(grep -c . "$art/list.txt")" = 3 ] || fail "the list should show three devices: $(cat "$art/list.txt")"
	"$keys" keys -K "$art/pc" identity | grep -q '^[0-9a-f]\{4\}-' || fail "pdisp keys identity printed no fingerprint"
	"$keys" keys -K "$art/pc" remove ab >/dev/null 2>&1 && fail "a 2-character prefix removed something"
	victim=$("$keys" keys -K "$art/phoneA" identity | cut -d' ' -f1)
	grep -q "$victim" "$art/list.txt" || fail "phone A is not in the list"
	"$keys" keys -K "$art/pc" remove "$victim" | grep -q "removed 1" || fail "pdisp keys remove did not remove the device"
	[ "$(nkeys)" = 2 ] || fail "after one removal $(nkeys) keys remain"
	start_daemon deny -Q accept -o
	run_viewer "$art/phoneA"
	[ "$vrc" = 5 ] || fail "the revoked device was not refused (exit $vrc)"
	stop_daemon
	start_daemon deny -Q accept -o
	run_viewer "$art/phoneB"
	[ "$vrc" = 0 ] && streams || fail "the device that was not revoked stopped working (exit $vrc)"
	stop_daemon
	echo "ok 9: devices listed and revoked with pdisp-keys"
fi

# 8. an identity file that other users can read is refused
chmod 644 "$art/pc/identity"
"$daemon" -C "$sock" -p "$PORT" -K "$art/pc" -P deny -o >"$art/daemon.log" 2>&1; rc=$?
[ "$rc" = 1 ] && grep -q "cannot use the identity" "$art/daemon.log" || fail "a world-readable identity was accepted (exit $rc)"
chmod 600 "$art/pc/identity"
echo "ok 8: world-readable identity refused"
echo "PASS: pairing and connecting are two steps, each asked of the PC's user, only a pairing stores a key, strangers cannot disturb the daemon"
