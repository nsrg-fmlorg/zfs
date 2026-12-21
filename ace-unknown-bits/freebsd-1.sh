#!/bin/sh
# Local ZFS paths and FreeBSD NFSv4.1 loopback, then leave nfsd running
# for the Linux client on the runner.
set -x
D=/var/tmp/ace; O=$D/out
mkdir -p $O; cp ace-unknown-bits/*.c ace-unknown-bits/zdbscan.sh $D/; cd $D
cc -Wall -o fbsd_ace fbsd_ace.c && cc -Wall -o findace findace.c || exit 1
uname -a; freebsd-version -ku; zfs version
MASKS="0 0x00200000 0x00400000 0x00800000 0x00E00000 0x01000000"
truncate -s 512m $D/vdev
zpool create -O aclmode=passthrough -O aclinherit=passthrough \
    -O mountpoint=/t t $D/vdev || exit 1
zfs create t/fs
zfs get -H acltype,aclmode,aclinherit,version,xattr t/fs
for via in lib sys; do
	for m in $MASKS; do
		f=/t/fs/$via-$m; touch $f
		./fbsd_ace $via $f $m
		./fbsd_ace get $f
	done
done
# setfacl(1) only takes names or a fixed letter set; record what it says.
touch /t/fs/setfacl
setfacl -a 0 everyone@:0x00200000::allow /t/fs/setfacl; echo "setfacl rc $?"
setfacl -a 0 everyone@:r::allow /t/fs/setfacl; echo "setfacl rc $?"
getfacl -n /t/fs/setfacl

# NFSv4.1 loopback through the FreeBSD client.
printf '/t/fs -maproot=root\nV4: /\n' > /etc/exports
sysctl vfs.nfsd.nfs_privport=0
sysrc rpcbind_enable=YES mountd_enable=YES nfs_server_enable=YES \
    nfsv4_server_enable=YES nfsuserd_enable=YES
service rpcbind start; service nfsuserd start; service mountd start
service nfsd start; sleep 3
mkdir -p /n
mount -t nfs -o nfsv4,minorversion=1 127.0.0.1:/t/fs /n || exit 1
for via in lib sys; do
	for m in $MASKS; do
		f=nfs-$via-$m; touch /n/$f
		./fbsd_ace $via /n/$f $m
		./fbsd_ace get /n/$f
	done
done
umount /n
