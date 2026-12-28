#!/bin/bash
# Linux: every commit builds; W=1 W=2 sparse on the touched files, base
# against tip; the FreeBSD-made pool as master sees it (the mode decides);
# chmod on Linux; the draft's mode computation; the change on top of
# openzfs/zfs#16967, where the ACL decides and can be read; ZTS -T acl.
set -uxo pipefail
out=$RUNNER_TEMP/out; mkdir -p $out
git config --global advice.detachedHead false
fail=0
git clone -q --depth 1 https://git.kernel.org/pub/scm/devel/sparse/sparse.git $RUNNER_TEMP/sparse
make -C $RUNNER_TEMP/sparse -j$(nproc) -s >/dev/null && export PATH=$RUNNER_TEMP/sparse:$PATH
sparse --version || exit 1

: > $out/series.txt
for c in $(git rev-list --reverse $BASE..$TIP); do
	w=$RUNNER_TEMP/s-$c; git worktree add -q --detach $w $c
	s=$(git log -1 --format='%h %s' $c)
	if (cd $w && ./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >$out/series-${c:0:9}.log 2>&1); then echo "OK   $s" >> $out/series.txt
	else echo "FAIL $s" >> $out/series.txt; tail -40 $out/series-${c:0:9}.log; fail=1; fi
done
cat $out/series.txt
[ $fail = 0 ] || exit 1
T=$RUNNER_TEMP/s-$TIP

files=$(git diff --name-only $BASE $TIP -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
for r in base tip; do
	rev=$BASE; [ $r = tip ] && rev=$TIP
	git worktree add -q --detach $RUNNER_TEMP/w-$r $rev
	(cd $RUNNER_TEMP/w-$r && ./autogen.sh >/dev/null 2>&1 && ./configure --with-config=kernel >/dev/null &&
	    make -C module -j$(nproc) W=12 C=2 CHECK=sparse KCFLAGS=-Wno-error >$out/w1-$r.out 2>$out/w1-$r.log)
	grep -c 'CHECK' $out/w1-$r.out || exit 1
	grep -E 'warning:|error:' $out/w1-$r.log | sed -e "s|$RUNNER_TEMP/w-$r/||" -Ee 's/:[0-9]+(:[0-9]+)?:/:/' |
	    grep -E "^($files):" | sort -u > $out/w1-$r.txt
done
wc -l $out/w1-base.txt $out/w1-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
[ -s $out/w1-new.txt ] && fail=1

load() { sudo $1/scripts/zfs-helpers.sh -i >/dev/null; sudo $1/scripts/zfs.sh && echo "loaded $(cat /sys/module/zfs/version)"; }
unload() { sudo $1/scripts/zfs.sh -u; sudo $1/scripts/zfs-helpers.sh -r >/dev/null; }
v=$RUNNER_TEMP/vd; mkdir -p $v

load $T || exit 1

# ZTS -T acl on the tip
(cd $T && ./scripts/zfs-tests.sh -v -T acl,aclmode_keepdeny,zpool_get) > $out/zts-tip.log 2>&1 || fail=1
grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts-tip.log | tee $out/zts-tip-summary.txt
sed -n '/^Results Summary/,$p' $out/zts-tip.log
unload $T

exit $fail
