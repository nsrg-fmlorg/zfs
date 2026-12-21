#!/bin/bash
# Build each commit; W=1 and sparse on the touched files, base against
# tip; ZTS -T acl on the tip.
set -uxo pipefail
out=$RUNNER_TEMP/out
mkdir -p $out
git config --global advice.detachedHead false
fail=0
# The packaged sparse is too old for the runner's kernel; build it.
git clone -q --depth 1 https://git.kernel.org/pub/scm/devel/sparse/sparse.git $RUNNER_TEMP/sparse
make -C $RUNNER_TEMP/sparse -j$(nproc) -s >/dev/null && export PATH=$RUNNER_TEMP/sparse:$PATH
sparse --version || exit 1
: > $out/series.txt
for c in $(git rev-list --reverse $BASE..$TIP); do
	git checkout -q $c
	s=$(git log -1 --format='%h %s')
	if ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >$out/series-$(git log -1 --format=%h).log 2>&1; then
		echo "OK   $s" >> $out/series.txt
	else
		echo "FAIL $s" >> $out/series.txt
		tail -40 $out/series-$(git log -1 --format=%h).log
		fail=1
	fi
done
cat $out/series.txt
[ $fail = 0 ] || exit 1

files=$(git diff --name-only $BASE $TIP -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
for r in base tip; do
	rev=$BASE; [ $r = tip ] && rev=$TIP
	git worktree add -q --detach $RUNNER_TEMP/w-$r $rev
	(cd $RUNNER_TEMP/w-$r && ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --with-config=kernel >/dev/null &&
	    make -C module -j$(nproc) W=1 C=2 CHECK=sparse KCFLAGS=-Wno-error \
	    >$out/w1-$r.out 2>$out/w1-$r.log)
	grep -c 'CHECK' $out/w1-$r.out || exit 1
	
	grep -E 'warning:|error:' $out/w1-$r.log | sed -e "s|$RUNNER_TEMP/w-$r/||" \
	    -e 's/:[0-9]*:[0-9]*:/:/' | grep -E "^($files):" | sort -u > $out/w1-$r.txt
	grep -cE 'warning:|error:' $out/w1-$r.log
done
wc -l $out/w1-base.txt $out/w1-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
[ -s $out/w1-new.txt ] && fail=1

git checkout -q $TIP
./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
    make -j$(nproc) -s >/dev/null 2>&1 || exit 1
sudo ./scripts/zfs-helpers.sh -i
sudo ./scripts/zfs.sh
./scripts/zfs-tests.sh -v -T acl > $out/zts.log 2>&1 || fail=1
grep -E '^Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts.log | tee $out/zts-summary.txt
sed -n '/^Results Summary/,$p' $out/zts.log
exit $fail
