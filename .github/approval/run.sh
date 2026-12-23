#!/bin/sh
# Run the tests with these tags and print the log of whatever didn't pass.
D=/mnt/zts
rc=0
./scripts/zfs-tests.sh -v -d $D -s 3G -T "$1" >$D/out.txt 2>&1 || rc=$?
grep '\[FAIL\]\|\[KILLED\]\|\[SKIP\]\|^PASS\|^FAIL\|^SKIP\|^KILLED\|^Running Time\|^Percent' $D/out.txt
R=$(ls -d /var/tmp/test_results/2* | sort | tail -1)
sudo chmod -R a+rX /var/tmp/test_results
grep '\[FAIL\]\|\[KILLED\]' $D/out.txt | sed 's,.*Test: .*/functional/\([^ ]*\).*,\1,' |
while read t; do
	echo "=== $t"
	f=$(find $R -path "*/$t/merged" | head -1)
	[ -n "$f" ] || f=$(find $R -path "*/$(basename $t)/merged" | head -1)
	[ -n "$f" ] && sed '/Tailing last/,$d' "$f" | tail -${LINES_PER_TEST:-60}
done
mkdir -p $D/logs && cp -r $R $D/logs/
[ $rc = 0 ] || tail -30 $D/out.txt
exit $rc
