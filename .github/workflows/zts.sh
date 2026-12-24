#!/bin/sh
# Run the tests that matter here one by one, and show the log of a failure.
res=/var/tmp/test_results
for t in coldtier/cold_move coldtier/cold_age coldtier/cold_snapshot \
    coldtier/cold_encryption coldtier/cold_missing coldtier/cold_write_error \
    coldtier/cold_crash coldtier/cold_neg coldtier/cold_mirror \
    cli_root/zpool_get/zpool_get_002_pos \
    fault/suspend_on_probe_errors alloc_class/alloc_class_001_pos \
    alloc_class/alloc_class_010_pos alloc_class/alloc_class_013_pos \
    cli_root/zfs_rewrite/zfs_rewrite cli_root/zfs_rewrite/zfs_rewrite_physical \
    cli_root/zfs_rewrite/zfs_rewrite_skip_current; do
	sleep 1
	timeout -k 10 600 ./scripts/zfs-tests.sh -v -t "tests/functional/$t" \
	    >one.log 2>&1
	cat one.log >>zts.log
	grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)\]' one.log |
	    grep -vE '/(setup|cleanup) '
	if grep -qE '\[(FAIL|KILLED)\]' one.log ||
	    ! grep -qE '\[(PASS|SKIP)\]' one.log; then
		echo "FAILED $t" >>failed
		echo "::group::$t"
		tail -5 one.log
		sudo sh -c "cat \$(ls -td $res/2* | head -1)/log" |
		    sed '/Performing test-fail callback/,$d' | tail -60
		echo "::endgroup::"
	fi
done
sudo dmesg | grep -iE 'verify|assert|BUG|panic|WARNING:' | head -20
[ ! -e failed ] || { cat failed; exit 1; }
