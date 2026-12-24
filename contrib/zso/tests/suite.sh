#!/bin/bash
# The parts that CI runs next to each other.  BIN has the test build.
HERE=$(cd "$(dirname "$0")" && pwd)
L=$HERE/limit.sh
case $1 in
zfs)	exec $L 300 "$HERE/zfs.sh" ;;
old)	# older programs, and what is left without F_SETDELEG
	$L 300 "$HERE/zfs.sh"; E=$?
	$L 1200 "$HERE/cache.sh" || E=1
	ZSO_BREAK=nodeleg $L 600 "$HERE/cache.sh" basic race names rights rollback receive \
	    crash rewind reimport store key && exit $E ;;
cache)	exec $L 1200 "$HERE/cache.sh" ;;
mutants)
	exec $L 1500 "$HERE/mutants.sh" ;;
scale)	exec $L 1800 "$HERE/scale.sh" ;;
fuzz)	exec $L 1500 "$HERE/fuzz.sh" ;;
speed)	export BIN=${BIN%-test}
	$L 600 "$HERE/speed.sh"; $L 200 "$HERE/compare.sh" ;;
esac
