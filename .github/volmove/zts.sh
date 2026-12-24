#!/bin/bash
# Run the tests one by one, and show the log of a failure.
res=/var/tmp/test_results
rm -f failed
sudo dmesg -C
for t in "$@"; do
	timeout -k 10 480 ./scripts/zfs-tests.sh -v -t "tests/functional/$t" \
	    >one.log 2>&1
	grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)\]' one.log |
	    grep -vE '/(setup|cleanup) '
	if grep -qE '\[(FAIL|KILLED)\]' one.log ||
	    ! grep -qE '\[PASS\]' one.log; then
		echo "$t" >>failed
		echo "::group::$t"
		sudo sh -c "cat \$(ls -td $res/2* | head -1)/log" |
		    sed '/Performing test-fail callback/,/Performing local/d' |
		    tail -40
		sudo dmesg | grep -v systemd | tail -60
		echo "::endgroup::"
	else
		sudo sh -c "grep -hE 'NOTE: (writer|moved)|held for|busy|Retry in' \
		    \$(ls -td $res/2* | head -1)/log"
	fi
	sudo pkill -9 -x zmove
	if sudo dmesg | grep -qE 'PANIC|VERIFY|ASSERT|BUG:'; then
		echo "the kernel is broken, no use to go on"
		break
	fi
	sleep 1
done
sudo dmesg | grep -iE 'verify|assert|BUG|panic|WARNING:|blocked for more' |
    head -20
[ ! -e failed ] || { cat failed; exit 1; }
