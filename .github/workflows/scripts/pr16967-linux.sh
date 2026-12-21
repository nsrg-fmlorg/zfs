#!/bin/bash
# Build every commit of the series, compare W=1 warnings in the files
# the series touches against the base, then install the tip and run
# ZTS -T acl (which includes acl/nfsv4/nfsacl_001 from the series).
set -uxo pipefail
out=$RUNNER_TEMP/out
mkdir -p $out
TIP=${TIP:-$(git rev-parse HEAD~1)}
git config --global advice.detachedHead false
uname -r | tee $out/kernel.txt
fail=0
: > $out/series.txt
series=$(git rev-list --reverse $BASE..$TIP)
[ "${SKIP_SERIES:-0}" = 1 ] && series=""
for c in $series; do
	git checkout -q $c
	h=$(git log -1 --format=%h)
	s=$(git log -1 --format='%h %s')
	git clean -qfdx
	if ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --enable-debug --with-config=all >$out/configure-$h.log 2>&1 &&
	    make -j$(nproc) -s >$out/build-$h.log 2>&1; then
		echo "OK   $s" >> $out/series.txt
	else
		echo "FAIL $s" >> $out/series.txt
		tail -60 $out/build-$h.log
		fail=1
	fi
done
cat $out/series.txt

# W=1 on the module, base and tip, each in its own worktree
files=$(git diff --name-only $BASE $TIP -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
for r in base tip; do
	rev=$BASE; [ $r = tip ] && rev=$TIP
	git worktree add -q --detach $RUNNER_TEMP/w-$r $rev
	(cd $RUNNER_TEMP/w-$r && ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --with-config=kernel >/dev/null &&
	    make -C module -j$(nproc) W=1 KCFLAGS=-Wno-error >/dev/null 2>$out/w1-$r.log)
	grep -E 'warning:' $out/w1-$r.log | sed -e "s|$RUNNER_TEMP/w-$r/||" \
	    -e 's/:[0-9]*:[0-9]*:/:/' | grep -E "^($files):" | sort -u > $out/w1-$r.txt
	# userland with the tree's own warning flags plus -Wextra
	(cd $RUNNER_TEMP/w-$r && ./configure --with-config=user \
	    CFLAGS="-O2 -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers" \
	    >/dev/null && make -j$(nproc) -s >/dev/null 2>$out/wu-$r.log)
	grep -E 'warning:' $out/wu-$r.log | sed -e "s|$RUNNER_TEMP/w-$r/||" \
	    -e 's/:[0-9]*:[0-9]*:/:/' | grep -E "($files):" | sort -u > $out/wu-$r.txt
done
wc -l $out/w1-base.txt $out/w1-tip.txt $out/wu-base.txt $out/wu-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
comm -13 $out/wu-base.txt $out/wu-tip.txt | tee $out/wu-new.txt

git checkout -q $TIP
git clean -qfdx
./autogen.sh >/dev/null 2>&1
./configure --enable-debug --with-config=all >/dev/null
make -j$(nproc) -s >/dev/null 2>&1 || fail=1
sudo make install >$out/install.log 2>&1 || { tail -40 $out/install.log; fail=1; }
sudo ldconfig
sudo depmod -a
# The runner's kernel carries its own zfs.ko, which modprobe prefers to
# the one make install put under extra/; load the built ones.
sudo ./scripts/zfs.sh -u >/dev/null 2>&1 || true
sudo ./scripts/zfs.sh || fail=1
cat /sys/module/zfs/version | tee $out/module-version.txt
grep -q '^2\.4\.99' /sys/module/zfs/version || exit 1
python3 -c 'import libzfsacl, zfsacltests; print(libzfsacl.__file__)' \
    2>&1 | tee $out/python-import.txt
/usr/local/share/zfs/zfs-tests.sh -v -T acl > $out/zts.log 2>&1 || fail=1
grep -E '^Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts.log | tee $out/zts-summary.txt
sed -n '/^Results Summary/,$p' $out/zts.log
(cd /var/tmp/test_results/current && tar -czf $out/zts-results.tgz .) || true
exit $fail
