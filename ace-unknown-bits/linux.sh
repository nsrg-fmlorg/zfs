#!/bin/sh
# OpenZFS PR 16967 on Linux: system.nfs4_acl_xdr.
set -x
O=$1; mkdir -p $O
gcc -Wall -o lx_ace ace-unknown-bits/lx_ace.c && gcc -Wall -o findace ace-unknown-bits/findace.c || exit 1
uname -a; zfs version
truncate -s 512M $O/../vdev
sudo zpool create -O acltype=nfsv4 -O aclmode=passthrough \
    -O aclinherit=passthrough -O mountpoint=/t t $O/../vdev || exit 1
sudo zfs create t/fs
zfs get -H acltype,aclmode,aclinherit,version,xattr t/fs
for m in 0 0x00200000 0x00400000 0x00800000 0x00E00000 0x01000000; do
	f=/t/fs/xdr-$m; sudo touch $f
	sudo ./lx_ace zfs set $f $m
	sudo ./lx_ace zfs get $f
done
sudo zpool export t && sudo zpool import -d $(dirname $O)/ t || exit 1
for f in /t/fs/*; do sudo ./lx_ace zfs get $f; done
sudo zpool sync t
ls -li /t/fs
cp ace-unknown-bits/zdbscan.sh .
# zdb finds no cachefile for a pool imported with -d here; read the
# exported pool's labels instead.
sudo zpool export t
sudo ZDB="zdb -e -p $(dirname $O)" sh ./zdbscan.sh t t/fs fs $O
sudo zpool import -d $(dirname $O) t && sudo zpool destroy t
