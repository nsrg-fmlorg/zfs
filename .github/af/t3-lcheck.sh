#!/bin/bash
# Build each commit; W=1, W=2 and sparse on the touched files, base against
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
	    make -C module -j$(nproc) W=12 C=2 CHECK=sparse KCFLAGS=-Wno-error \
	    >$out/w1-$r.out 2>$out/w1-$r.log)
	grep -c 'CHECK' $out/w1-$r.out || exit 1
	
	grep -E 'warning:|error:' $out/w1-$r.log | sed -e "s|$RUNNER_TEMP/w-$r/||" \
	    -e 's/:[0-9]*:[0-9]*:/:/' | grep -E "^($files):" | sort -u > $out/w1-$r.txt
	grep -cE 'warning:|error:' $out/w1-$r.log
done
wc -l $out/w1-base.txt $out/w1-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
[ -s $out/w1-new.txt ] && fail=1

zts() { # label dir
	(cd $2 && ./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >/dev/null 2>&1) || { echo "build $1 failed"; return 1; }
	sudo $2/scripts/zfs-helpers.sh -i
	sudo $2/scripts/zfs.sh || return 1
	cat /sys/module/zfs/version
	(cd $2 && ./scripts/zfs-tests.sh -v -T acl) > $out/zts-$1.log 2>&1; rc=$?
	grep -E '^Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts-$1.log | tee $out/zts-$1-summary.txt
	sed -n '/^Results Summary/,$p' $out/zts-$1.log
	sudo $2/scripts/zfs.sh -u
	sudo $2/scripts/zfs-helpers.sh -r >/dev/null
	return $rc
}
# chown on #16967 (acltype=nfsv4): a named entry for the new owner
# changes the recomputed mode; read it back after a remount.
gcc -Wall -o $RUNNER_TEMP/setacl $RUNNER_TEMP/fu-lx-setacl.c || exit 1
Bm=$((0x80|0x8|0x20000|0x100000))
chowncheck() { # label dir
	local T=$2 v=$RUNNER_TEMP/vd
	mkdir -p $v; truncate -s 256M $v/c.img
	sudo $T/zpool create -O acltype=nfsv4 -O mountpoint=/c c $v/c.img || return 1
	sudo touch /c/f
	sudo $RUNNER_TEMP/setacl /c/f 0:0:u2999:$((6|Bm)) 0:0:owner@:$((1|Bm)) 0:0:group@:$((1|Bm)) 0:0:everyone@:$((1|Bm))
	echo "chown-check $1 before $(stat -c '%A %u' /c/f)"
	sudo chown 2999 /c/f
	echo "chown-check $1 after-chown $(stat -c '%A %u' /c/f)"
	sudo $T/zfs unmount c && sudo $T/zfs mount c
	echo "chown-check $1 after-remount $(stat -c '%A %u' /c/f)"
	sudo $T/zpool destroy c; rm -f $v/c.img
}
zts v3 $RUNNER_TEMP/w-tip || fail=1
for x in v2:$BASE v3:$TIP; do
	l=${x%%:*}
	git diff $MASTER ${x#*:} -- module/os/linux/zfs/zfs_acl.c module/os/linux/zfs/zfs_vnops_os.c > $RUNNER_TEMP/$l.diff
	w=$RUNNER_TEMP/w-16967-$l
	git worktree add -q --detach $w $PR16967
	patch -d $w -f -p1 -i $RUNNER_TEMP/$l.diff < /dev/null || exit 1
	(cd $w && ./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >/dev/null 2>&1) || exit 1
	sudo $w/scripts/zfs-helpers.sh -i; sudo $w/scripts/zfs.sh || exit 1
	chowncheck 16967-$l $w | tee -a $out/chown.txt
	if [ $l = v3 ]; then
		(cd $w && ./scripts/zfs-tests.sh -v -T acl) > $out/zts-16967-v3.log 2>&1
		sed -n '/^Results Summary/,$p' $out/zts-16967-v3.log
	fi
	sudo $w/scripts/zfs.sh -u; sudo $w/scripts/zfs-helpers.sh -r >/dev/null
done
cat $out/chown.txt
exit $fail
