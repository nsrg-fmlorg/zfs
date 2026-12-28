#!/bin/bash
# Linux: the pool and the streams of old.sh at the ZFS of the distribution.
set -u
o=$RUNNER_TEMP/fold v=$RUNNER_TEMP/vd; mkdir -p $v
r() { sudo "$@"; echo "   -> rc $? : $*"; }
sudo apt-get install -y -qq zfsutils-linux >/dev/null 2>&1; sudo modprobe zfs || exit 1
zfs version; xz -dc $o/z.img.xz >$v/z.img; truncate -s 256M $v/n.img
echo "-- import"; r zpool import -N -d $v z
echo "-- import, read-only"; r zpool import -N -o readonly=on -d $v z
sudo zfs get -H -o name,value,source aclmode z/full; r zpool export z
r zpool create -O mountpoint=/n n $v/n.img
for s in plain full full-p full-R child; do echo "-- receive $s"; sudo zfs receive -u n/$s <$o/$s.s; echo "   -> rc $?"; done
sudo zfs list -r -o name,aclmode n; sudo zpool destroy n
sudo dmesg | grep -E 'VERIFY|PANIC|BUG:' | head
