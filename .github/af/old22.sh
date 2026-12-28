#!/bin/sh
# old22.sh: the pool and the streams of old.sh at ZFS 2.2 (FreeBSD 14).
set -u
out=/var/tmp/out; mkdir -p $out /var/tmp/pool; i=/var/tmp/old
xz -dc $i/z.img.xz > /var/tmp/pool/z.img; truncate -s 512m /var/tmp/n.img
kldload zfs 2>/dev/null
r() { "$@"; echo "   -> rc $? : $*"; }
{
uname -r; zfs version
echo "-- import"; r zpool import -o cachefile=none -d /var/tmp/pool z
echo "-- import, read-only"; r zpool import -o cachefile=none -o readonly=on -d /var/tmp/pool z
zfs get -H -o name,value,source aclmode z/full; getfacl -qn /z/full/f; r zpool export z
zpool create -f -o cachefile=none -O mountpoint=/n n /var/tmp/n.img
for s in plain full full-p full-R child; do echo "-- receive $s"; r zfs receive -u n/$s < $i/$s.s; done
zfs list -r -o name,aclmode n; zfs mount -a; for s in full full-p; do getfacl -qn /n/$s/f; done
zpool destroy n
} > $out/old22.txt 2>&1
cat $out/old22.txt
