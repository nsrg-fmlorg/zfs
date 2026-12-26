#!/bin/bash
# Import on Linux a pool made on FreeBSD: xpool/dir has aclscope=directory
# and must not mount, xpool/file must.
set -uxo pipefail
img=$1
./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug >/dev/null &&
    make -j$(nproc) -s >/dev/null 2>&1 || exit 1
sudo ./scripts/zfs-helpers.sh -i
sudo ./scripts/zfs.sh
dir=$(dirname $img)
sudo ./zpool import -d $dir -N xpool || exit 1
fail=0
sudo ./zpool get -H feature@aclscope xpool
sudo ./zfs get -H -o name,value aclscope xpool/dir xpool/file
sudo ./zfs set mountpoint=/mnt/file xpool/file || fail=1
sudo ./zfs set mountpoint=/mnt/dir xpool/dir || fail=1
mountpoint -q /mnt/file || { echo "xpool/file did not mount"; fail=1; }
if sudo ./zfs mount xpool/dir 2>$RUNNER_TEMP/err; then
	echo "xpool/dir with aclscope=directory mounted"; fail=1
fi
cat $RUNNER_TEMP/err
grep -q "aclscope=directory is not supported" $RUNNER_TEMP/err || fail=1
mountpoint -q /mnt/dir && { echo "/mnt/dir is mounted"; fail=1; }
if sudo ./zfs set aclscope=directory xpool/file 2>$RUNNER_TEMP/err; then
	echo "aclscope=directory could be set on Linux"; fail=1
fi
cat $RUNNER_TEMP/err
grep -q "aclscope=directory is not supported" $RUNNER_TEMP/err || fail=1
# Back to file, it mounts.
sudo ./zfs set aclscope=file xpool/dir || fail=1
sudo ./zfs mount xpool/dir || fail=1
mountpoint -q /mnt/dir || fail=1
sudo ./zpool export xpool || fail=1
# The streams: that of xpool/dir must be refused, that of xpool/file taken.
truncate -s 128m $RUNNER_TEMP/r.img
sudo ./zpool create -O mountpoint=none rpool $RUNNER_TEMP/r.img || exit 1
if sudo ./zfs receive rpool/dir < $dir/dir.zs 2>$RUNNER_TEMP/err; then
	echo "RESULT the stream with aclscope=directory was taken"; fail=1
else
	echo "RESULT the stream with aclscope=directory was refused"
fi
cat $RUNNER_TEMP/err
sudo ./zfs receive rpool/file < $dir/file.zs && echo "RESULT the other stream was taken" || fail=1
sudo ./zfs list -r rpool
sudo ./zpool export rpool || fail=1
exit $fail
