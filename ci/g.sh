#!/bin/sh
# g.sh mode modvariant : guest side
MODE=$1; MV=$2
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
Z=/home/runner/zb
D=/tmp/t/fs
U="setpriv --reuid=65534 --regid=65534 --clear-groups"
P='BUG|KASAN|Redzone|fortify|detected buffer|Oops|Write of size|Read of size|RIP:|zfs_copy|zfs_getacl|zfs_vsec|Object |Padding |allocated by|freed by|tnv |Tainted|located|overwritten|instead of'
echo "### $MODE $MV"; uname -r; cat /proc/cmdline; nproc
insmod $Z/mods/$MV/spl.ko || exit 1
insmod $Z/mods/$MV/zfs.ko || exit 1
cat /sys/module/zfs/version
truncate -s 2G /tmp/vdev
zpool create -o cachefile=none -O acltype=nfsv4 -O aclmode=passthrough \
    -O aclinherit=passthrough -O mountpoint=/tmp/t t /tmp/vdev || exit 1
zfs create t/fs && chmod 1777 $D || exit 1
zfs get -H -o property,value acltype,aclmode,aclinherit t/fs
c() {
	echo "### case $*"
	dmesg -C
	$U "$@"; echo "rc $?"
	sleep 1
	dmesg | grep -aE "$P" | cut -c1-200 | head -${LIM:-80}
}
case $MODE in
base)
	c nx setget $D/c0 0:0:1:0x001f01ff:1 0:0:1:0x00120081:3
	c nx ctl $D/ctl
	c nx d1 $D/d1
	c nx setget $D/c1 5:0:0:0x1:4242 0:0:0:0:0x6001 0:0:0:0:0x6002 0:0:0:0:0x6003 0:0:0:0:0x6004 0:0:0:0:0x6005
	c nx setget $D/c9 0:0:1:0x001f01ff:1 5:0:1:0x00120081:3
	;;
slub)
	c nx ctl $D/ctl
	LIM=200 c nx d1 $D/d1
	c nx d1 $D/d1b
	;;
instr)
	LIM=200 c nx d1 $D/d1
	;;
e3)
	LIM=40 c nx e3 $D 60 48
	;;
e2)
	LIM=40 c nx e2 $D 100 48
	;;
esac
echo "### dmesg tail"; dmesg | tail -40 | cut -c1-200
echo "### done"
