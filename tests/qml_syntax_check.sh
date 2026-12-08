#!/usr/bin/env bash
# Every QML file of the GUI must parse. A syntax error makes the whole window fail to load ("Type PairingDialog unavailable"), and the integration check that
# shows it needs a display; qmllint finds it without one. Other qmllint warnings (unresolved imports and the like) are not errors here.
# usage: qml_syntax_check.sh <qml directory>
set -u
dir=$1
command -v qmllint >/dev/null 2>&1 || { echo "SKIP: qmllint is not installed"; exit 77; }
bad=0
for f in "$dir"/*.qml; do
	out=$(qmllint "$f" 2>&1 | grep -E "\[syntax\]")
	[ -z "$out" ] || { echo "FAIL: $out"; bad=1; }
done
[ "$bad" = 0 ] && echo "PASS: every QML file in $dir parses"
exit $bad
