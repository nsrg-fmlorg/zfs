#!/bin/bash
# openzfs/zfs#20348 follow-up, on Linux: import the two FreeBSD images
# (fb: the base ZFS; ff: the first change; fv: both changes) on six
# builds, and on the #16967 builds also set the same ACLs on Linux.
# For each object: the mode, pflags (0x4 = ZFS_ACL_TRIVIAL), the ACL
# where it can be read, and whether owner u1 can open a file for
# writing or create a file in a directory.  Then the same again, to
# see whether the ACL or the mode changed.
set -uxo pipefail
out=$RUNNER_TEMP/out
mkdir -p $out
git config --global advice.detachedHead false
gcc -Wall -o $RUNNER_TEMP/setacl .github/workflows/scripts/fu-lx-setacl.c || exit 1
SA="sudo $RUNNER_TEMP/setacl"
sudo groupadd -g 3000 g
sudo useradd -M -u 2001 -g 3000 u1
Bm=$((0x80|0x8|0x20000|0x100000))
rw=$((3|Bm)); rwp=$((7|Bm)); r=$((1|Bm)); rwx=$((0x23|Bm)); rwxp=$((0x27|Bm)); rx=$((0x21|Bm))
img=$RUNNER_TEMP/img
mkdir -p $RUNNER_TEMP/vd
for p in fb ff fv; do zstd -q -d -o $img-$p $RUNNER_TEMP/fbsd/$p.img.zst || exit 1; done
for x in v1:$V1 v2:$V2; do
	git -C $GITHUB_WORKSPACE diff $MASTER ${x#*:} -- module/os/linux/zfs/zfs_acl.c > $RUNNER_TEMP/${x%%:*}.diff
	[ -s $RUNNER_TEMP/${x%%:*}.diff ] || exit 1
done
T=

build() { # label rev [patch]
	local w=$RUNNER_TEMP/w-$1
	git -C $GITHUB_WORKSPACE worktree add -q --detach $w $2 || exit 1
	if [ -n "${3:-}" ]; then
		patch -d $w -f -p1 -i $3 < /dev/null || exit 1
		git -C $w diff --stat
	fi
	(cd $w && ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >$out/build-$1.log 2>&1) ||
	    { tail -40 $out/build-$1.log; exit 1; }
	if [ -n "$T" ]; then
		sudo $T/scripts/zfs.sh -u
		sudo $T/scripts/zfs-helpers.sh -r >/dev/null
	fi
	T=$w
	sudo $T/scripts/zfs-helpers.sh -i >/dev/null
	sudo $T/scripts/zfs.sh || exit 1
	echo "##### $1 $(git -C $w log -1 --format='%h %s') $(cat /sys/module/zfs/version)"
}
zp() { sudo $T/zpool "$@"; }
zf() { sudo $T/zfs "$@"; }

show() { # build pool ds obj
	local x=/$2/$3/$4 fl
	fl=$(sudo $T/zdb -dddd $2/$3 $(stat -c %i $x) | awk '$1=="pflags"{print $2}')
	echo "$1 $2/$3/$4 $(stat -c %A $x) pflags=$fl"
	$SA $x 2>&1 | sed 's/^/    /'
}
access() { # build pool ds
	local o x r
	for o in f fn fp; do
		x=/$2/$3/$o
		sudo -u u1 sh -c "echo x 1<> $x" 2>/dev/null && r=ok || r=refused
		echo "$1 u1 open-rw $2/$3/$o: $r"
	done
	for o in dd dn dp; do
		x=/$2/$3/$o
		sudo -u u1 touch $x/new-$1 2>/dev/null && r=ok || r=refused
		echo "$1 u1 create $2/$3/$o: $r"
	done
}
round() { # build pool ds
	local o
	echo "=== $1 $2/$3 acltype=$(zf get -H -o value acltype $2/$3)"
	for o in f fn fp dd dn dp; do show $1 $2 $3 $o; done
	access $1 $2 $3
	zp sync $2
	echo "--- after access"
	for o in f fn fp dd dn dp; do show $1 $2 $3 $o; done
}
fbsd() { # build
	local p
	for p in fb ff fv; do
		cp --sparse=always $img-$p $RUNNER_TEMP/vd/$p.img
		zp import -d $RUNNER_TEMP/vd $p || exit 1
		round $1 $p n; round $1 $p d
		zp export $p
		rm -f $RUNNER_TEMP/vd/$p.img
	done
}
linux() { # build
	truncate -s 256M $RUNNER_TEMP/vd/lx.img
	zp create -O acltype=nfsv4 -O mountpoint=/lx lx $RUNNER_TEMP/vd/lx.img || exit 1
	zf create lx/n
	sudo chmod 755 /lx /lx/n
	cd /lx/n
	sudo touch f fn fp; sudo mkdir dd dn dp
	sudo chown 2001:3000 f fn fp dd dn dp
	$SA f 0:0:owner@:$rw 0:0:group@:$r 0:0:everyone@:$r
	$SA fn 0:0:u2999:$r 0:0:owner@:$rw 0:0:group@:$r 0:0:everyone@:$r
	$SA fp 0:0:owner@:$rwp 0:0:group@:$r 0:0:everyone@:$r
	$SA dd 0:0:owner@:$rwx 0:0:group@:$rx 0:0:everyone@:$rx
	$SA dn 0:0:u2999:$r 0:0:owner@:$rwx 0:0:group@:$rx 0:0:everyone@:$rx
	$SA dp 0:0:owner@:$rwxp 0:0:group@:$rx 0:0:everyone@:$rx
	cd /
	zp sync lx
	round $1 lx n
	zp destroy lx
	rm -f $RUNNER_TEMP/vd/lx.img
}

{
build master $MASTER; fbsd master
build master-v1 $V1; fbsd master-v1
build master-v2 $V2; fbsd master-v2
build 16967 $PR16967; fbsd 16967; linux 16967
build 16967-v1 $PR16967 $RUNNER_TEMP/v1.diff; fbsd 16967-v1; linux 16967-v1
build 16967-v2 $PR16967 $RUNNER_TEMP/v2.diff; fbsd 16967-v2; linux 16967-v2
sudo $T/scripts/zfs.sh -u
} 2>&1 | tee $out/run.log | grep -v '^+'
grep -E ' u1 ' $out/run.log | grep -v '^+' > $out/access.txt
cat $out/access.txt
