#!/bin/sh
# A1-A4 on Linux with openzfs/zfs#16967 (system.nfs4_acl_xdr).
set -u
D=$1; mkdir -p $D
gcc -Wall -o $D/setacl $(dirname $0)/lx_setacl.c || exit 1
S="sudo $D/setacl"
uname -a; zfs version
truncate -s 512M $D/vdev
sudo zpool create -O acltype=nfsv4 -O mountpoint=/t t $D/vdev || exit 1
m() { printf '%-28s %s\n' "$1" "$(stat -c %A "$2")"; }
acl() { $S "$1"; }
# READ_DATA 1 WRITE_DATA 2 APPEND_DATA 4 EXECUTE 0x20; B = READ_ATTRIBUTES
# READ_NAMED_ATTRS READ_ACL SYNCHRONIZE, as on FreeBSD.
B=$((0x80|0x8|0x20000|0x100000)); FULL=0x1f01ff
r=$((1|B)); rw=$((3|B)); rp=$((5|B)); rwp=$((7|B))
rx=$((0x21|B)); rwxp=$((0x27|B))

echo "== A1: mode from an ACL, write bit"
sudo zfs create -o aclmode=passthrough t/a1
cd /t/a1
sudo touch w-only wp p-only e-w deny-p named-owner named-ogroup
$S w-only 0:0:owner@:$rw 0:0:group@:$r 0:0:everyone@:$r
$S wp 0:0:owner@:$rwp 0:0:group@:$r 0:0:everyone@:$r
$S p-only 0:0:owner@:$rp 0:0:group@:$r 0:0:everyone@:$r
$S e-w 0:0:owner@:$r 0:0:group@:$r 0:0:everyone@:$rw
$S deny-p 1:0:owner@:4 0:0:owner@:$rwp 0:0:group@:$r 0:0:everyone@:$r
$S named-owner 0:0:u0:$rwp 0:0:owner@:$r 0:0:group@:$r 0:0:everyone@:$r
$S named-ogroup 0:0:g0:$rwp 0:0:owner@:$r 0:0:group@:$r 0:0:everyone@:$r
for f in w-only wp p-only e-w deny-p named-owner named-ogroup; do m $f $f; acl $f; done

echo "== A2: aclinherit=passthrough(-x), owner@/group@/everyone@ inheritable"
for ai in passthrough passthrough-x restricted; do
	sudo zfs create -o aclinherit=$ai -o aclmode=passthrough t/a2-$ai
	d=/t/a2-$ai/d; sudo mkdir $d
	$S $d 0:3:owner@:$FULL 0:3:group@:$rwxp 0:3:everyone@:$rx
	sudo sh -c "cd $d; umask 077; touch f0600; mkdir d0700; umask 022; touch f0644"
	for f in f0600 d0700 f0644; do m "$ai $f (umask)" $d/$f; done
	acl $d/f0600
done

echo "== A3: aclmode=restricted, an inherited named ACE"
for am in restricted discard groupmask passthrough; do
	sudo zfs create -o aclmode=$am t/a3-$am
	d=/t/a3-$am/d; sudo mkdir $d
	$S $d 0:0:owner@:$FULL 0:0:group@:$rx 0:0:everyone@:$rx 0:3:g5:$rwxp
	sudo sh -c "cd $d; umask 077; touch f0600; mkdir d0700"
	for f in f0600 d0700; do m "$am $f (umask 077)" $d/$f; done
	acl $d/f0600
done

echo "== A4: chmod with a named ALLOW entry"
for am in passthrough groupmask discard restricted; do
	sudo zfs create -o aclmode=$am t/a4-$am
	f=/t/a4-$am/f; sudo touch $f
	$S $f 0:0:g5:$rwp 0:0:owner@:$((rwp|0x10|0x100|0x40000|0x80000)) 0:0:group@:$r 0:0:everyone@:$r
	sudo chmod 600 $f; echo "$am chmod 600 rc $?"
	m "$am after chmod 600" $f; acl $f
done
cd /; sudo zpool destroy t
