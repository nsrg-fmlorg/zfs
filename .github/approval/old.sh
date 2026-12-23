#!/bin/bash
# The commands of the distribution, which know nothing of approvals, against
# the module with a policy in force.
set -eu
O=/home/runner/old/root
W=/mnt/old
mkdir -p $W
LIB=$(dirname $(find $O -name 'libzfs.so.4*' | head -1))
old() {
	local c=$1; shift
	c=$(find $O -type f -name $c -path '*bin*' | head -1)
	LD_LIBRARY_PATH=$LIB $c "$@"
}
refused() {
	if out=$("$@" 2>&1); then echo "NOT REFUSED: $*"; exit 1; fi
	echo "refused: $*: $out"
}
old zfs version || true
truncate -s 512M $W/vdev
ssh-keygen -q -t ed25519 -N '' -f $W/k
./zpool create -O mountpoint=$W/mnt oldtest $W/vdev
./zfs create -o approval=on oldtest/p
./zfs create oldtest/p/fs
./zfs snapshot oldtest/p/fs@a
./zfs snapshot oldtest/p/fs@b
date > $W/mnt/p/fs/f
sign() {
	./zpool approval show oldtest $1 > $W/t; rm -f $W/t.sig
	ssh-keygen -q -Y sign -n zfs-approval -f $W/k $W/t
	./zpool approval approve oldtest $1 $W/t.sig
}
./zpool approval policy -n 1 oldtest $W/k.pub
sign 1
refused old zfs destroy oldtest/p/fs@b
refused old zfs destroy -r oldtest/p
./zfs mount -a
./zfs hold keep oldtest/p/fs@a
refused old zfs rollback oldtest/p/fs@b
refused old zfs release keep oldtest/p/fs@a
refused old zfs rename oldtest/p/fs oldtest/fs
refused old zfs set approval=off oldtest/p
refused old zfs inherit approval oldtest/p
refused old zpool destroy oldtest
./zfs list -t all -r oldtest
./zpool approval request oldtest destroy oldtest/p/fs@b
sign 2
old zfs destroy oldtest/p/fs@b
./zpool approval status oldtest
./zpool approval request oldtest destroy-pool
sign 3
./zfs mount -a
old zpool destroy oldtest
rm -rf $W
echo old commands: OK
