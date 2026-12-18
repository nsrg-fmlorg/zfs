#!/bin/bash
# Run inside the VM, on a kernel whose nfsd passes NFSv4 ACLs to the
# file system's inode operations: do the AFS bits go through GETATTR and
# SETATTR, what does a server answer that will not take them, and is a
# lock from a client judged by k.
# usage: afs-wg-vm.sh <zfs tree> <label> <dir for the capture>
set -u
Z=$1 label=$2 save=$3
PATH=$Z:$PATH
A=$Z/tests/zfs-tests/tests/functional/acl/aclscope
. $(dirname $0)/afs-wg-common.sh
helpers
uname -r
echo "zfs: $label $(git -C $Z log -1 --format='%h %s')"
insmod $Z/module/spl.ko || { echo "FAIL: spl"; exit 1; }
insmod $Z/module/zfs.ko || { echo "FAIL: zfs"; exit 1; }
B=/run/zn
mkdir -p $B
mount -t tmpfs tmpfs $B
truncate -s 1G $B/img
zpool create -f -O acltype=nfsv4 -O aclinherit=passthrough -O xattr=sa \
    -m $B/tank tank $B/img || { echo "FAIL: pool"; exit 1; }
zfs create -o aclscope=directory tank/afs
zfs create tank/file
S=$B/tank/afs
chmod 0777 $S $B/tank/file
kdir $S/k
for p in /sys/module/nfsd/parameters/nfs4_disable_idmapping \
    /sys/module/nfs/parameters/nfs4_disable_idmapping; do
	[ -e $p ] && echo Y > $p
done
mount -t tmpfs tmpfs /var/lib/nfs
mkdir -p /var/lib/nfs/rpc_pipefs /var/lib/nfs/v4recovery
touch /var/lib/nfs/etab /var/lib/nfs/rmtab
mount -t rpc_pipefs sunrpc /var/lib/nfs/rpc_pipefs
mount -t nfsd nfsd /proc/fs/nfsd
rpcbind -w 2>/dev/null || true
opts=rw,sync,no_root_squash,no_subtree_check
exportfs -o $opts,fsid=0,crossmnt 127.0.0.1:$B/tank
exportfs -o $opts,fsid=1 127.0.0.1:$S
exportfs -o $opts,fsid=2 127.0.0.1:$B/tank/file
rpc.mountd
rpc.nfsd 4
traceon
M=$B/a
mkdir -p $M $B/b
tcpdump -i lo -s 0 -w $save/vm-$label.pcap port 2049 > /dev/null 2>&1 &
tpid=$!
sleep 2
mnt vers=4.2 /afs $M || { echo "FAIL: mount"; exit 1; }
mnt vers=4.2 /file $B/b || { echo "FAIL: mount"; exit 1; }

echo > $T/trace
echo "== GETATTR: set on the server, read by the client"
# Under aclscope=directory only a directory has an ACL of its own; a
# file shows the entries it takes from its directory.
mkdir $S/g; chmod 0755 $S/g
python3 $A/aclscope_nfs4acl.py add $S/g 5002 r+kABCDEFGH fdi
echo "RESULT $label local set rc=$?"
: > $S/g/f
echo "server g: $(python3 $A/aclscope_nfs4acl.py mask $S/g | tr '\n' ' ')"
echo "client g: $(python3 $A/aclscope_nfs4acl.py mask $M/g 2>&1 | tr '\n' ' ')"
echo "server g/f: $(python3 $A/aclscope_nfs4acl.py mask $S/g/f | tr '\n' ' ')"
echo "client g/f: $(python3 $A/aclscope_nfs4acl.py mask $M/g/f 2>&1 | tr '\n' ' ')"
echo "nfs4_getfacl on the client:"; nfs4_getfacl $M/g 2>&1

echo "== SETATTR: one bit at a time from the client"
for r in k A B C D E F G H; do
	mkdir $S/s$r; chmod 0755 $S/s$r
	python3 $A/aclscope_nfs4acl.py add $M/s$r 5002 r+$r '' 2> $B/err
	echo "RESULT $label client set r+$r rc=$? $(tail -1 $B/err)"
	echo "server s$r: $(python3 $A/aclscope_nfs4acl.py mask $S/s$r | head -1)"
done
mkdir $S/sall; chmod 0755 $S/sall
python3 $A/aclscope_nfs4acl.py add $M/sall 5002 r+kABCDEFGH fdi 2> $B/err
echo "RESULT $label client set r+kABCDEFGH rc=$? $(tail -1 $B/err)"
echo "server sall: $(python3 $A/aclscope_nfs4acl.py mask $S/sall | head -1)"
python3 $A/aclscope_nfs4acl.py add $M/g/f 5002 r '' 2> $B/err
echo "RESULT $label client set on a file rc=$? $(tail -1 $B/err)"
umount $M
mnt vers=4.2 /afs $M
for r in k A B C D E F G H all; do
	echo "client s$r after remount: $(python3 $A/aclscope_nfs4acl.py mask $M/s$r 2>&1 | head -1)"
done

echo "== a client tool that does not know the bits edits the ACL"
nfs4_setfacl -a A::1234:r $M/g; echo "nfs4_setfacl rc=$?"
nfs4_getfacl $M/g
echo "server after: $(python3 $A/aclscope_nfs4acl.py mask $S/g | tr '\n' ' ')"

echo "== aclscope=file refuses the bits"
: > $B/tank/file/f; chmod 0644 $B/tank/file/f
python3 $A/aclscope_nfs4acl.py add $B/b/f 5002 r+k '' 2> $B/err
echo "RESULT $label aclscope=file client set r+k rc=$? $(tail -1 $B/err)"
python3 $A/aclscope_nfs4acl.py add $B/b/f 5002 r '' 2> $B/err
echo "RESULT $label aclscope=file client set r rc=$? $(tail -1 $B/err)"
python3 $A/aclscope_nfs4acl.py add $B/tank/file/f 5002 r+k '' 2> $B/err
echo "RESULT $label aclscope=file local set r+k rc=$? $(tail -1 $B/err)"
umount $M $B/b
sleep 1
kill $tpid; wait $tpid 2>/dev/null
nfserrs

echo "== locks"
lockrun "$label server" - $S/k
for le in 1 0; do
	sysctl -q -w fs.leases-enable=$le
	mnt vers=4.2 /afs $M
	lockrun "$label client lock leases=$le" $M $M/k
	umount $M
done
echo "PASS: vm $label done"
