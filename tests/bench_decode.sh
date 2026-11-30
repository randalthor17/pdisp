#!/usr/bin/env bash
# Decoder ceiling of the connected Android device (docs/quality.md, "Decoder ceiling"): pushes a recording to the app, runs the decode-only
# benchmark (android/app/src/main/cpp/bench.c) for each operating rate and prints one result line per run.
# usage: tests/bench_decode.sh RECORDING.bin hevc|h264 WIDTH HEIGHT [RATE...]      (default rates: 0 100 120)
# env:   PDISP_BENCH_PKG   the app's package (default dev.pdisp; a build made with PDISP_APP_ID_SUFFIX=.test is dev.pdisp.test)
#        PDISP_BENCH_SECS  seconds per run (default 10); ADB the adb command (default adb)
# Make a recording with: build/enc_synth -C hevc -m -n 300 -W 2304 -H 1440 -o rec.bin   (or ffmpeg with one slice per picture)
# Stop pdispd first if its USB mode is on: it switches an attached phone to accessory mode, which drops adb.
set -eu
[ $# -ge 4 ] || { sed -n 2,9p "$0"; exit 2; }
rec=$1 codec=$2 w=$3 h=$4; shift 4
rates=${*:-0 100 120}
pkg=${PDISP_BENCH_PKG:-dev.pdisp} secs=${PDISP_BENCH_SECS:-10} adb=${ADB:-adb}
dir=/sdcard/Android/data/$pkg/files
name=$(basename "$rec")
$adb shell "mkdir -p $dir" >/dev/null
$adb push "$rec" "$dir/$name" >/dev/null
for r in $rates; do
	$adb shell "rm -f $dir/bench-result.txt"
	$adb shell am start -n "$pkg/dev.pdisp.MainActivity" --es bench "$name" --es codec "$codec" --ei width "$w" --ei height "$h" --ei rate "$r" --ei seconds "$secs" >/dev/null
	out=
	for _ in $(seq 1 $((secs * 2 + 30))); do
		out=$($adb shell "cat $dir/bench-result.txt 2>/dev/null" | tr -d '\r') || true
		[ -n "$out" ] && break
		sleep 1
	done
	echo "rate $r: ${out:-no result}"
	$adb shell am force-stop "$pkg" >/dev/null
done
