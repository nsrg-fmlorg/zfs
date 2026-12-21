#!/bin/bash
# What system.nfs4_acl_xdr of #16967 does with an access mask bit ZFS has
# no name for, and with an ACE type above 16 bits.
set -x
out=$RUNNER_TEMP/out
mkdir -p $out
exec > >(tee $out/probe.log) 2>&1
TIP=$(git rev-parse HEAD~1)
git checkout -q $TIP
git log -1 --format='%H %s'
./autogen.sh >/dev/null 2>&1
./configure --enable-debug --with-config=all >/dev/null || exit 1
make -j$(nproc) -s >/dev/null 2>$out/build.log || { tail -40 $out/build.log; exit 1; }
sudo make install >/dev/null 2>&1 || exit 1
sudo ldconfig; sudo depmod -a; sudo modprobe zfs || exit 1
uname -r; cat /sys/module/zfs/version
gcc -Wall -o $RUNNER_TEMP/xdrace .github/workflows/scripts/xdrace.c || exit 1
X=$RUNNER_TEMP/xdrace
truncate -s 512M $RUNNER_TEMP/vdev
sudo zpool create -O acltype=nfsv4 -O aclmode=passthrough \
    -O aclinherit=passthrough -O mountpoint=/t t $RUNNER_TEMP/vdev || exit 1
sudo zfs create t/fs
zfs get -H acltype,aclmode,aclinherit,xattr t/fs

echo "== A: access mask bits ZFS has no name for"
for m in 0x00120081 0x00320081 0x00520081 0x00920081 0x00f20081 0x01120081; do
	f=/t/fs/mask-$m; sudo touch $f
	sudo $X set $f 0 $m
	sudo $X get $f | grep 'ace 1'
done

echo "== B: ACE type above 16 bits"
# everyone@ READ_DATA|WRITE_DATA|READ_ATTRIBUTES|READ_ACL|SYNCHRONIZE
RW=0x00120083
for t in 0x0 0x1 0x10000 0x10001 0x5; do
	f=/t/fs/type-$t
	sudo sh -c "echo base > $f"; sudo chmod 600 $f
	sudo $X set $f $t $RW
	sudo $X get $f | grep 'ace 1'
	if sudo -u nobody sh -c "echo nobody >> $f" 2>/dev/null; then
		echo "type $t: nobody could write"
	else
		echo "type $t: nobody could not write"
	fi
	sudo cat $f
done

echo "== after export and import"
sudo zpool export t && sudo zpool import -d $RUNNER_TEMP t || exit 1
for f in /t/fs/*; do sudo $X get $f | grep 'ace 1'; done
sudo zpool destroy t
exit 0
