#!/bin/bash
# Linux: every commit builds; W=1 W=2 sparse on the touched files, base
# against tip; the FreeBSD-made pool as master sees it (the mode decides);
# chmod on Linux; the draft's mode computation; the change on top of
# openzfs/zfs#16967, where the ACL decides and can be read; ZTS -T acl.
set -uxo pipefail
out=$RUNNER_TEMP/out; mkdir -p $out
git config --global advice.detachedHead false
fail=0
sudo groupadd -g 3100 proj; sudo groupadd -g 3101 other
sudo useradd -M -u 2101 -g 3100 m1; sudo useradd -M -u 2102 -g 3100 m2; sudo useradd -M -u 2103 -g 3101 o1
gcc -Wall -O1 -o $RUNNER_TEMP/acc .github/af/acc.c || exit 1
gcc -Wall -o $RUNNER_TEMP/setacl .github/af/fu-lx-setacl.c || exit 1
A="sudo $RUNNER_TEMP/acc"; SA="sudo $RUNNER_TEMP/setacl"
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
	grep -E 'warning:|error:' $out/w1-$r.log | sed -e "s|$RUNNER_TEMP/w-$r/||" -e 's/:[0-9]*:[0-9]*:/:/' |
	    grep -E "^($files):" | sort -u > $out/w1-$r.txt
done
wc -l $out/w1-base.txt $out/w1-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
[ -s $out/w1-new.txt ] && fail=1

load() { sudo $1/scripts/zfs-helpers.sh -i >/dev/null; sudo $1/scripts/zfs.sh && echo "loaded $(cat /sys/module/zfs/version)"; }
unload() { sudo $1/scripts/zfs.sh -u; sudo $1/scripts/zfs-helpers.sh -r >/dev/null; }
v=$RUNNER_TEMP/vd; mkdir -p $v
set +x
load $T || exit 1
(cd $T && ./scripts/zfs-tests.sh -v -T acl) > $out/zts-tip.log 2>&1 || fail=1
grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts-tip.log | tee $out/zts-tip-summary.txt
sed -n '/^Results Summary/,$p' $out/zts-tip.log
unload $T
# Only with #16967 can an NFSv4 ACL be set on Linux: without and with the change.
git diff $BASE $TIP -- module include > $RUNNER_TEMP/tip.diff
Bm=$((0x80|0x20000|0x100000)); rwxp=$((0x27)); r=$((1|Bm)); own=$((0x1601bf))
for q in base tip; do
	p=$RUNNER_TEMP/w-16967-$q; git worktree add -q --detach $p $PR16967
	if [ $q = tip ]; then
		patch -d $p -f -p1 -i $RUNNER_TEMP/tip.diff < /dev/null > $out/16967-patch.txt 2>&1 || { cat $out/16967-patch.txt; exit 1; }
		# it has one more caller of zfs_acl_chmod()
		perl -0pi -e 's/(zfs_acl_chmod\(S_ISDIR\(mode\), mode, B_TRUE,\s*[^;]*?,\s*)(\w+\);)/$1-1ULL, -1ULL, $2/' $p/module/os/linux/zfs/zfs_acl.c
		grep -A4 'zfs_acl_chmod(' $p/module/os/linux/zfs/zfs_acl.c
	fi
	(cd $p && ./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >$out/build-16967-$q.log 2>&1) || { grep -B2 -A6 'error:' $out/build-16967-$q.log | head -60; exit 1; }
	load $p || exit 1
	rm -f $v/l.img; truncate -s 256M $v/l.img
	sudo $p/zpool create -O acltype=nfsv4 -O mountpoint=/l l $v/l.img || exit 1
	{
	for am in passthrough groupmask; do
		sudo $p/zfs create -o aclmode=$am l/$am
		sudo exportfs -o rw,no_root_squash,fsid=7$([ $am = groupmask ] && echo 1),insecure 127.0.0.1:/l/$am
		for c in owner-allow owner-deny ogroup-allow ogroup-deny; do
			case $c in
			owner-allow) e=0:0:u2101:$rwxp ;; owner-deny) e=1:0:u2101:1 ;;
			ogroup-allow) e=0:0:g3100:$rwxp ;; ogroup-deny) e=1:0:g3100:6 ;;
			esac
			for m in 640 604 460 047 000 777; do
				f=/l/$am/$c-$m; sudo touch $f; sudo chown 2101:3100 $f; sudo chmod 644 $f
				$SA $f $e 0:0:owner@:$own 0:0:group@:$r 0:0:everyone@:$r || echo "setacl failed"
				sudo chmod $m $f; echo "$q am=$am $c chmod $m | rc $? | $($A $f)"
			done
			f=/l/$am/nfs-$c; sudo touch $f; sudo chmod 644 $f
			$SA $f $e 0:0:owner@:$own 0:0:group@:$r 0:0:everyone@:$r || echo "setacl failed"
			echo "$q am=$am $c nfs 640 | $(sudo python3 .github/af/nfs3set.py /l/$am nfs-$c 640 2101 3100 2>&1 | tail -1) | $($A $f)"
		done
	done
	} 2>&1 | tee $out/linux-$q.txt
	sudo exportfs -ua; sudo systemctl stop nfs-server; sudo $p/zpool destroy l; sudo systemctl start nfs-server
	[ $q = tip ] && { (cd $p && ./scripts/zfs-tests.sh -v -T acl) > $out/zts-16967.log 2>&1; sed -n '/^Results Summary/,$p' $out/zts-16967.log; }
	unload $p
done
sudo dmesg | grep -iE 'VERIFY|PANIC|ASSERT|BUG:' && fail=1
exit $fail
