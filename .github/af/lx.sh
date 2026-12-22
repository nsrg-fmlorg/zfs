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
	grep -E 'warning:|error:' $out/w1-$r.log | sed -e "s|$RUNNER_TEMP/w-$r/||" -Ee 's/:[0-9]+(:[0-9]+)?:/:/' |
	    grep -E "^($files):" | sort -u > $out/w1-$r.txt
done
wc -l $out/w1-base.txt $out/w1-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
[ -s $out/w1-new.txt ] && fail=1

load() { sudo $1/scripts/zfs-helpers.sh -i >/dev/null; sudo $1/scripts/zfs.sh && echo "loaded $(cat /sys/module/zfs/version)"; }
unload() { sudo $1/scripts/zfs.sh -u; sudo $1/scripts/zfs-helpers.sh -r >/dev/null; }
v=$RUNNER_TEMP/vd; mkdir -p $v

# The ZFS of the distribution does not know the value.
{
sudo apt-get install -y -qq zfsutils-linux 2>&1 | tail -3; cat /sys/module/zfs/version
if sudo modprobe zfs; then
	zfs version; xz -dc $RUNNER_TEMP/fbsd/fi.img.xz > $v/fi.img
	echo "-- import"; sudo zpool import -N -d $v fi; echo "rc $?"
	echo "-- import, read-only"; sudo zpool import -N -o readonly=on -d $v fi; echo "rc $?"
	sudo zfs get -H -o name,value,source aclmode fi/full; sudo zpool export fi
	truncate -s 256M $v/n.img; sudo zpool create -O mountpoint=/n n $v/n.img
	for s in full full-p child; do
		echo "-- receive $s"; sudo zfs receive -u n/$s < $RUNNER_TEMP/fold/$s.s; echo "rc $?"
	done
	sudo zfs list -r -o name,aclmode n; sudo zpool destroy n; sudo zpool list
	sudo systemctl stop zfs-zed; sudo modprobe -r zfs; lsmod | grep -E '^(zfs|spl)'
	rm -f $v/*.img
else echo "no zfs module for $(uname -r)"; fi
sudo apt-get purge -y -qq zfsutils-linux zfs-zed >/dev/null 2>&1
} 2>&1 | tee $out/linux-distro.txt

# The pool made on FreeBSD by the change, on Linux master + the change.
set +x
load $T || exit 1
xz -dc $RUNNER_TEMP/fbsd/fi.img.xz > $v/fi.img
sudo $T/zpool import -d $v fi || exit 1
{
for am in passthrough full; do
	sudo $T/zfs get -H -o name,value aclmode fi/$am
	for f in /fi/$am/f-* /fi/$am/s-*; do echo "linux am=$am ${f##*/} | $($A $f)"; done
	# chmod on Linux
	for c in trivial named named-deny named-owner named-owner-deny named-ogroup-deny other-bits; do for m in 470 047 640; do
		f=/fi/$am/f-$c-640; sudo chmod $m $f
		echo "linux am=$am chmod here $c $m | $($A $f)"
	done; done
	f=/fi/$am/f-named-640; echo "linux am=$am rt named |$($A rt $f)"
done
} 2>&1 | tee $out/linux-master.txt
sudo $T/zpool export fi; rm -f $v/fi.img

# ZTS -T acl on the tip
(cd $T && ./scripts/zfs-tests.sh -v -T acl,aclmode_full,zpool_get) > $out/zts-tip.log 2>&1 || fail=1
grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts-tip.log | tee $out/zts-tip-summary.txt
sed -n '/^Results Summary/,$p' $out/zts-tip.log
unload $T

# On top of #16967.
p=$RUNNER_TEMP/w-16967; git worktree add -q --detach $p $PR16967
git diff $BASE $TIP -- module include > $RUNNER_TEMP/tip.diff
patch -d $p -f -p1 -i $RUNNER_TEMP/tip.diff < /dev/null > $out/16967-patch.txt 2>&1
if python3 .github/af/p16967.py $p; then
	cat $out/16967-patch.txt
	# #16967 has one more caller of zfs_acl_chmod(); give it the new argument.
	perl -0pi -e 's/(zfs_acl_chmod\(S_ISDIR\(mode\), mode, B_TRUE,\s*[^;]*?,\s*)(\w+\);)/$1B_FALSE, 0, 0, $2/' $p/module/os/linux/zfs/zfs_acl.c
	grep -A3 'zfs_acl_chmod(S_ISDIR(mode), mode' $p/module/os/linux/zfs/zfs_acl.c
	(cd $p && ./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >$out/build-16967.log 2>&1) || { grep -B2 -A6 'error:' $out/build-16967.log | head -60; exit 1; }
	load $p || exit 1
	truncate -s 256M $v/l.img
	sudo $p/zpool create -O acltype=nfsv4 -O mountpoint=/l l $v/l.img || exit 1
	gcc -Wall -O1 -o $RUNNER_TEMP/back .github/af/back.c || exit 1
	sudo $p/zfs create -o aclmode=full l/back; sudo $p/zfs set sync=disabled l
	sudo $RUNNER_TEMP/back /l/back 1 2>&1 | tee $out/linux-16967-back.txt
	Bm=$((0x80|0x20000|0x100000)); rwxp=$((0x27|Bm)); r=$((1|Bm)); rw=$((7|Bm)); own=$((0x1601bf))
	{
	for am in passthrough groupmask full; do
		sudo $p/zfs create -o aclmode=$am l/$am
		for c in named named-deny named-ogroup-deny audit; do for m in 640 470 047; do
			f=/l/$am/f-$c-$m; sudo touch $f; sudo chown 2101:3100 $f; sudo chmod 644 $f
			case $c in
			named) $SA $f 0:0:u2102:$rwxp 0:0:u2103:$rwxp 0:0:owner@:$own 0:0:group@:$r 0:0:everyone@:$r ;;
			named-deny) $SA $f 1:0:u2102:1 1:0:g3101:1 0:0:owner@:$own 0:0:group@:$r 0:0:everyone@:$r ;;
			named-ogroup-deny) $SA $f 1:0:g3100:6 0:0:owner@:$own 0:0:group@:$rw 0:0:everyone@:$r ;;
			audit) $SA $f 2:0x10:everyone@:2 2:0x10:u2102:2 0:0:owner@:$own 0:0:group@:$r 0:0:everyone@:$r ;;
			esac
			echo "16967 am=$am $c $m | setacl rc $? | before $($A $f)"
			[ $m = 640 ] && $SA $f
			sudo chmod $m $f
			echo "16967 am=$am $c $m | chmod rc $? | after $($A $f)"
			$SA $f
		done; done
		f=/l/$am/f-named-640; echo "16967 am=$am rt named |$($A rt $f)"
		d=/l/$am/dir; sudo mkdir $d; sudo chown 2101:3100 $d
		$SA $d 0:3:group@:$rwxp 0:3:u2102:$rwxp 0:0:owner@:$((own|0x40)) 0:0:everyone@:$((0x21|Bm))
		sudo chmod 750 $d; echo "16967 am=$am dir chmod 750 | $($A $d)"; $SA $d
		sudo sh -c "umask 022; touch $d/f; mkdir $d/s"; sudo chown 2101:3100 $d/f $d/s
		for x in f s; do echo "16967 am=$am dir below $x | $($A $d/$x)"; $SA $d/$x; done
	done
	} 2>&1 | tee $out/linux-16967.txt
	sudo $p/zpool destroy l
	(cd $p && ./scripts/zfs-tests.sh -v -T acl,aclmode_full,zpool_get) > $out/zts-16967.log 2>&1
	grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts-16967.log | tee $out/zts-16967-summary.txt
	unload $p
else
	cat $out/16967-patch.txt; echo "does not apply on #16967" | tee -a $out/linux-16967.txt
fi
exit $fail
