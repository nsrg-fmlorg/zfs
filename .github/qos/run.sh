#!/bin/sh
# run.sh minutes: run the iolimit tests one by one, the new ones first, and
# print the end of the log of whatever doesn't pass. Stop at the deadline, or
# if one hangs, saying where.
D=/mnt/zts
T=$PWD/tests/zfs-tests/tests/functional/iolimit
R=/var/tmp/test_results
end=$(($(date +%s) + $1 * 60))
all=$(cd $T && ls *.ksh | sed 's/\.ksh$//' | grep -v '^setup$\|^cleanup$\|^iolimit_random$')
new=$(git diff --diff-filter=A --name-only e6f6f641fa -- $T | sed 's/.*\///;s/\.ksh$//' |
    grep '^iow\|^iolimit_[dmprs]\|_isolation$' | grep -v random)
old=$(echo "$all" | grep -vx "$new")
# The defaults stop a test after ten minutes, some need longer.
perl -pi -e 's/^timeout = 600$/timeout = 2700/' scripts/zfs-tests.sh
case ${SHARD:-0} in
0) TESTS=$(cat .github/qos/some);;
1) TESTS="$new filesystem_bw_recv filesystem_bw_send volume_bw_recv volume_bw_send
    filesystem_op_single filesystem_op_multiple filesystem_bw_single filesystem_bw_combined";;
2) TESTS="inheritance filesystem_bw_hierarchical_horizontal filesystem_bw_hierarchical_vertical_read filesystem_bw_multiple";;
3) TESTS="filesystem_bw_hierarchical_vertical_total filesystem_bw_hierarchical_vertical_write volume_bw_single volume_bw_multiple volume_bw_combined";;
4) TESTS="volume_bw_hierarchical_horizontal volume_bw_hierarchical_vertical_read volume_bw_hierarchical_vertical_total volume_bw_hierarchical_vertical_write";;
esac
rc=0
cp .github/qos/*.ksh $T/ 2>/dev/null; chmod +x $T/*.ksh
[ "$SHARD$(uname)" = 1FreeBSD ] && TESTS="ctl_data $TESTS"
for t in ${TESTS:-$new $old}; do
	if [ $(date +%s) -gt $end ]; then
		echo "NOTRUN $t"
		continue
	fi
	s=$(date +%s)
	timeout -k 30 ${LIMIT:-2800} ./scripts/zfs-tests.sh -v -d $D -s 3G \
	    -t $T/$t.ksh >$D/out.txt 2>&1
	r=$?
	res=$(grep "/$t.ksh (.*\[[A-Z]*\]" $D/out.txt | sed 's/.*\[\([A-Z]*\)\].*/\1/' | tail -1)
	echo "$t ${res:-NONE} rc=$r $(($(date +%s) - s))s"
	case $t in ioweight*) grep -h "NOTE" $(awk '/^Log directory/ { print $3 }' $D/out.txt)/log;; esac
	[ "$res" = PASS ] && continue
	rc=1
	d=$(awk '/^Log directory/ { print $3 }' $D/out.txt)
	[ -n "$d" ] || d=$(ls -dt $R/2* | head -1)
	sudo cat $d/log | sed 's/^[0-9:.]* //' |
	    sed '/Tailing last .* dmesg/,/End of dmesg/d;/^Leaked state/d' |
	    grep -av '^20..-..-..T\|^[0-9]\{10\} \|^SUCCESS: zfs set iolimit.*none\|====' |
	    tail -${LINES:-60} | cut -c1-250
	if [ $r = 124 ] || [ $r = 137 ]; then
		tail -5 $D/out.txt
		echo "--- hung; blocked threads:"
		sudo sh -c 'for p in /proc/[0-9]*; do
			case "$(cut -d")" -f2 $p/stat | cut -c2)" in D)
				echo "$p $(tr "\0" " " <$p/cmdline) $(cat $p/comm)"
				cat $p/stack;; esac; done' 2>/dev/null | head -200
		ps -ef | grep 'ksh\|zfs\|zpool\|fio\|dd ' | grep -v grep | tail -30
		break
	fi
	[ -n "$res" ] || tail -20 $D/out.txt
done
exit $rc
