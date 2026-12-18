#!/bin/bash
# The runner's own kernel and nfsd, with the ZFS of this branch: where a
# lock from an NFSv4 client is decided, and what a server that does not
# know the AFS bits does with them.
# usage: afs-wg-stock.sh <zfs tree, modules loaded> <outdir>
set -u
Z=$1 out=$2
mkdir -p $out
exec > >(tee $out/stock.txt) 2>&1
PATH=$Z:$PATH
A=$Z/tests/zfs-tests/tests/functional/acl/aclscope
. $(dirname $0)/afs-wg-common.sh
helpers
uname -r
groupadd -g 5000 nfsg
for u in 1 2 3; do useradd -M -u 500$u -g 5000 nu$u; done
B=/var/tmp/aclnfs
mkdir -p $B
truncate -s 1G $B/img
zpool create -f -O acltype=nfsv4 -O aclinherit=passthrough -O xattr=sa \
    -m $B/tank tank $B/img || { echo "FAIL: pool"; exit 1; }
zfs create -o aclscope=directory tank/afs
S=$B/tank/afs
chmod 0777 $S
kdir $S/k
truncate -s 256M $B/ext.img
mkfs.ext4 -q $B/ext.img
E=$B/tank/ext
mkdir $E; mount -o loop,acl $B/ext.img $E
echo hello > $E/e; chmod 0644 $E/e

for p in /sys/module/nfsd/parameters/nfs4_disable_idmapping \
    /sys/module/nfs/parameters/nfs4_disable_idmapping; do
	[ -e $p ] && echo Y > $p
done
opts=rw,sync,no_root_squash,no_subtree_check
cat > /etc/exports << EOX
$B/tank 127.0.0.1($opts,fsid=0,crossmnt)
$S 127.0.0.1($opts,fsid=1)
$E 127.0.0.1($opts,fsid=2)
EOX
systemctl restart nfs-server
exportfs -ra
traceon
M=/mnt/afs
mkdir -p $M

echo "== on the server"
lockrun "server" - $S/k
for mo in nolock lock; do
	for le in 1 0; do
		sysctl -q -w fs.leases-enable=$le
		systemctl restart nfs-server
		mnt vers=4.2,$mo /afs $M ||
		    { echo "FAIL: mount $mo"; exit 1; }
		echo "== client mount $mo, fs.leases-enable=$le"
		grep " $M " /proc/mounts
		lockrun "client $mo leases=$le" $M $M/k
		umount $M
	done
done
sysctl -q -w fs.leases-enable=1

echo "== a server that does not know the bits"
echo > $T/trace
systemctl restart nfs-server
tcpdump -i lo -s 0 -w $out/stock.pcap port 2049 > /dev/null 2>&1 &
tpid=$!
sleep 2
mnt vers=4.2 /afs $M
echo "-- ZFS through the runner's nfsd"
getfattr -n system.nfs4_acl $M/k 2>&1 | head -2
python3 $A/aclscope_nfs4acl.py add $M/k 5002 r+k ''; echo "RESULT zfs-stock set r+k rc=$?"
umount $M
mnt vers=4.2 /ext $M
echo "-- ext4 with POSIX ACLs through the runner's nfsd"
python3 $A/aclscope_nfs4acl.py mask $M/e
for r in r r+k r+E r+A r+H; do
	python3 $A/aclscope_nfs4acl.py add $M/e 5002 $r ''
	echo "RESULT ext4 set $r rc=$?"
	echo "client after: $(python3 $A/aclscope_nfs4acl.py mask $M/e | tr '\n' ' ')"
	getfacl -n $E/e 2>/dev/null | grep 5002
	setfacl -b $E/e
done
umount $M
sleep 1
kill $tpid; wait $tpid 2>/dev/null
nfserrs
echo "PASS: stock done"
