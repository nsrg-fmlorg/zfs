#!/bin/bash
# Does taking the mode from owner@/group@ alone widen access on Linux?
#
# A deny naming the owning group, inherited ahead of group@, on a file
# that member u2 (not the owner) then tries to write.
#
#   16967-uncond  openzfs#16967 + the change on every acltype (v1)
#   16967-B       openzfs#16967 + the change only where acltype=nfsv4
#   master-uncond master + the change on Linux too (v1)
#   master-A      master + the change on FreeBSD only
#
# t/n (acltype=nfsv4): zpl_permission() checks the ACL; u2 must be
# refused whatever the mode says.  t/o (acltype set to off after the
# ACL): generic_permission() decides from i_mode.  t/m is left at
# nfsv4, which master treats as off, for the two master builds.
#
# Then W=1 and sparse on the files B touches, against #16967.
set -uxo pipefail
out=$RUNNER_TEMP/out
mkdir -p $out
fail=0
git config --global advice.detachedHead false
gcc -Wall -o $RUNNER_TEMP/setacl .github/workflows/scripts/no-setacl.c || exit 1
SA="sudo $RUNNER_TEMP/setacl"
sudo groupadd -g 3000 g
sudo useradd -M -u 2001 -g 3000 u1
sudo useradd -M -u 2002 -g 3000 u2
B=$((0x80|0x8|0x20000|0x100000))
FULL=0x1f01ff
rwxp=$((0x27|B)); rwp=$((7|B)); rx=$((0x21|B)); r=$((1|B))
mkdir -p $RUNNER_TEMP/vd
V=$RUNNER_TEMP/vd/vdev
T=

build() { # label rev [sed expression for zfs_acl.c]
	local w=$RUNNER_TEMP/w-$1
	git worktree add -q --detach $w $2 || exit 1
	if [ -n "${3:-}" ]; then
		sed -i "$3" $w/module/os/linux/zfs/zfs_acl.c
		git -C $w diff | tee $out/sed-$1.diff
		[ -s $out/sed-$1.diff ] || exit 1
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
	echo "== $1 $(git -C $w log -1 --format='%h %s') $(cat /sys/module/zfs/version)"
}
zp() { sudo $T/zpool "$@"; }
zf() { sudo $T/zfs "$@"; }

check() { # label file
	local m rc
	m=$(stat -c %A $2)
	sudo -u u2 sh -c "echo x >> $2" 2>/dev/null; rc=$?
	if [ $rc = 0 ]; then w=WRITES; else w=refused; fi
	printf '%-14s %-22s %s  u2 %s\n' "$1" "${2#/t/}" "$m" "$w" | tee -a $out/result.txt
	$SA $2 2>/dev/null | tee -a $out/result.txt
}
mkdir_acl() { # dir
	sudo mkdir $1 && sudo chown 2001:3000 $1
	$SA $1 1:0xb:g3000:6 0:3:owner@:$FULL 0:3:group@:$rwxp \
	    0:3:everyone@:$rx || exit 1
}
newfile() { # dir name
	sudo -u u1 sh -c "umask 022; touch $1/$2" || exit 1
}

# 1. #16967 with the change on every acltype.
build 16967-uncond $PR16967_B \
    's/fold = (zfsvfs->z_acl_type != ZFS_ACLTYPE_NFSV4);/fold = B_FALSE;/'
truncate -s 512M $V
zp create -O acltype=nfsv4 -O aclmode=passthrough \
    -O aclinherit=passthrough -O mountpoint=/t t $V || exit 1
sudo chmod 755 /t
zf create t/n; zf create t/o; zf create t/m
mkdir_acl /t/n/d; mkdir_acl /t/o/d; mkdir_acl /t/m/d
zf set acltype=off t/o
newfile /t/n/d f-uncond; newfile /t/o/d f-uncond
# The same ACL set directly on a file, on the enforcing dataset.
sudo touch /t/n/x-uncond; sudo chown 2001:3000 /t/n/x-uncond
$SA /t/n/x-uncond 1:0:g3000:6 0:0:owner@:$rwp 0:0:group@:$rwp 0:0:everyone@:$r
check 16967-uncond /t/n/d/f-uncond
check 16967-uncond /t/n/x-uncond
check 16967-uncond /t/o/d/f-uncond
zp export t

# 2. #16967 with B.
build 16967-B $PR16967_B
zp import -d $RUNNER_TEMP/vd t || exit 1
newfile /t/n/d f-B; newfile /t/o/d f-B
sudo touch /t/n/x-B; sudo chown 2001:3000 /t/n/x-B
$SA /t/n/x-B 1:0:g3000:6 0:0:owner@:$rwp 0:0:group@:$rwp 0:0:everyone@:$r
check 16967-B /t/n/d/f-B
check 16967-B /t/n/x-B
check 16967-B /t/o/d/f-B
zp export t

# 3, 4. master, where acltype=nfsv4 is treated as off.
build master-uncond $MASTER_UNCOND
zp import -d $RUNNER_TEMP/vd t || exit 1
newfile /t/m/d f-master-uncond
check master-uncond /t/m/d/f-master-uncond
zp export t

build master-A $MASTER_A
zp import -d $RUNNER_TEMP/vd t || exit 1
newfile /t/m/d f-master-A
check master-A /t/m/d/f-master-A
ls -l /t/m/d /t/o/d /t/n/d /t/n | tee -a $out/result.txt
zp export t
sudo $T/scripts/zfs.sh -u

echo "=== result"; cat $out/result.txt
# Expected: u2 writes only where the change applies and i_mode decides.
exp() { grep -q "^$1 *$2 .* u2 $3" $out/result.txt || { echo "MISMATCH $1 $2 $3"; fail=1; }; }
exp 16967-uncond n/d/f-uncond refused
exp 16967-uncond n/x-uncond refused
exp 16967-uncond o/d/f-uncond WRITES
exp 16967-B n/d/f-B refused
exp 16967-B n/x-B refused
exp 16967-B o/d/f-B refused
exp master-uncond m/d/f-master-uncond WRITES
exp master-A m/d/f-master-A refused

# W=1 and sparse on the files B touches, #16967 against B.
git clone -q --depth 1 https://git.kernel.org/pub/scm/devel/sparse/sparse.git $RUNNER_TEMP/sparse
make -C $RUNNER_TEMP/sparse -j$(nproc) -s >/dev/null && export PATH=$RUNNER_TEMP/sparse:$PATH
sparse --version || exit 1
files=$(git diff --name-only $PR16967 $PR16967_B -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
for r in base tip; do
	rev=$PR16967; [ $r = tip ] && rev=$PR16967_B
	git worktree add -q --detach $RUNNER_TEMP/k-$r $rev
	(cd $RUNNER_TEMP/k-$r && ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --with-config=kernel >/dev/null &&
	    make -C module -j$(nproc) W=1 C=2 CHECK=sparse KCFLAGS=-Wno-error \
	    >$out/w1-$r.out 2>$out/w1-$r.log)
	grep -c 'CHECK' $out/w1-$r.out || exit 1
	grep -E 'warning:|error:' $out/w1-$r.log | sed -e "s|$RUNNER_TEMP/k-$r/||" \
	    -e 's/:[0-9]*:[0-9]*:/:/' | grep -E "^($files):" | sort -u > $out/w1-$r.txt
	grep -cE 'warning:|error:' $out/w1-$r.log
done
wc -l $out/w1-base.txt $out/w1-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
[ -s $out/w1-new.txt ] && fail=1
exit $fail
