#!/bin/bash
# Build every commit of the series, compare W=1 warnings in the files
# the series touches against the base, then run ZTS -T acl on the tip.
set -uxo pipefail
out=$RUNNER_TEMP/out
mkdir -p $out
git config --global advice.detachedHead false
fail=0
: > $out/series.txt
for c in $(git rev-list --reverse $BASE..$TIP); do
	git checkout -q $c
	s=$(git log -1 --format='%h %s')
	if ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --enable-debug --with-config=all >$out/configure.log 2>&1 &&
	    make -j$(nproc) -s >$out/build-$(git log -1 --format=%h).log 2>&1; then
		echo "OK   $s" >> $out/series.txt
	else
		echo "FAIL $s" >> $out/series.txt
		tail -40 $out/build-$(git log -1 --format=%h).log
		fail=1
	fi
done
cat $out/series.txt
[ $fail = 0 ] || exit 1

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
done
wc -l $out/w1-base.txt $out/w1-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
[ -s $out/w1-new.txt ] && fail=1

git checkout -q $TIP
sudo ./scripts/zfs-helpers.sh -i
sudo ./scripts/zfs.sh
./scripts/zfs-tests.sh -v -T acl > $out/zts.log 2>&1 || fail=1
grep -E '^Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts.log | tee $out/zts-summary.txt
sed -n '/^Results Summary/,$p' $out/zts.log
(cd /var/tmp/test_results/current && tar -czf $out/zts-results.tgz .) || true
exit $fail
