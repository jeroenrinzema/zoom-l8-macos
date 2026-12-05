#!/bin/bash
# Hardware stress suite: loads build/ZoomL8.driver in the test host (tests/halhost.m), drives
# it like coreaudiod against the connected L-8, and verifies every recording with l8verify.
# Needs the L-8 connected at 48 kHz with the USB 1/2 channel and Master faders up (the
# driver's diagnostic tone is routed USB 1/2 -> Master L/R). Must NOT run while the
# installed driver (or another halhost) owns the L-8.
#
#   tests/stress.sh [quick|full]
set -uo pipefail
cd "$(dirname "$0")/.."
MODE=${1:-quick}
OUT=recordings/stress/$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"
DRV=build/ZoomL8.driver
TONES=(--tone 0:997 --tone 1:1499 --min-dbfs -60)
pass=0
fail=0

run() { # name, verify-args..., -- , halhost-args...
	local name=$1
	shift
	local vargs=()
	while [ "$1" != "--" ]; do vargs+=("$1"); shift; done
	shift
	echo "== $name: halhost record $*"
	build/halhost "$DRV" record -o "$OUT/$name.wav" --tone "$@" >"$OUT/$name.host.txt" 2>&1
	local hrc=$?
	build/l8verify "$OUT/$name.wav" "${TONES[@]}" ${vargs[@]+"${vargs[@]}"} >"$OUT/$name.verify.txt"
	local vrc=$?
	grep -E '^(io|status|storm|seize)' "$OUT/$name.host.txt" | cut -c1-200
	grep -E 'gaps=|RESULT' "$OUT/$name.verify.txt"
	if [ $hrc -eq 0 ] && [ $vrc -eq 0 ]; then
		pass=$((pass + 1))
		rm -f "$OUT/$name.wav"
	else
		fail=$((fail + 1))
		echo "   FAILED (host rc=$hrc, verify rc=$vrc); kept $OUT/$name.wav"
	fi
}

make -s driver tools build/unit_tests >/dev/null || exit 2
build/unit_tests >"$OUT/unit.txt" || { echo "unit tests failed"; fail=$((fail + 1)); }
python3 tests/verify_selftest.py >"$OUT/selftest.txt" || { echo "verifier self-test failed"; fail=$((fail + 1)); }
build/halhost "$DRV" props --threads 8 --seconds 5 | tee "$OUT/props.txt" | grep -q '0 unexpected results, uid translation ok' &&
	pass=$((pass + 1)) || { echo "property test failed"; fail=$((fail + 1)); }

D=30
[ "$MODE" = full ] && D=300
run clean -- -d $D
run concurrency -- -d $D --readers 3 --storm 8 --startstop 300 --seize-attack
run usb-losses --expect-gaps 3 --max-gap-ms 250 -- -d $D --losses 3
run stream-faults --expect-gaps 3 --max-gap-ms 400 -- -d $D --faults 3
run zoom-resets-blocked -- -d $D --zoom-resets 5 --seize-attack
for buf in 64 4096; do
	run "buffer-$buf" -- -d 20 --buffer $buf
done

build/l8ctl handback >/dev/null 2>&1 # give the L-8 back to whichever driver wants it
echo "stress suite ($MODE): $pass passed, $fail failed; logs in $OUT"
[ $fail -eq 0 ]
