#!/bin/bash
# Receive the streams on Linux with REV and see who may read.
set -uo pipefail
v=$1 rev=$2 in=$3 out=$RUNNER_TEMP/out; mkdir -p $out
git checkout -q $rev
{ ./autogen.sh && ./configure --enable-debug && make -j$(nproc) -s; } >$out/build.log 2>&1 || { tail -40 $out/build.log; exit 1; }
sudo ./scripts/zfs-helpers.sh -i >/dev/null; sudo ./scripts/zfs.sh || exit 1
sudo useradd -M -u 2101 alice; sudo useradd -M -u 2102 bob; chmod a+rx $HOME
truncate -s 1g $RUNNER_TEMP/r.img; sudo ./zpool create -O mountpoint=/r r $RUNNER_TEMP/r.img || exit 1
for f in $in/*.zs; do
	n=$(basename $f .zs); e=$(sudo ./zfs receive r/$n < $f 2>&1); rc=$?
	echo "linux=$v stream=$n rc=$rc aclscope=$(sudo ./zfs get -H -o value aclscope r/$n 2>/dev/null) mounted=$(sudo ./zfs get -H -o value mounted r/$n 2>/dev/null) alice=$(sudo -u alice cat /r/$n/d/f 2>/dev/null) bob=$(sudo -u bob cat /r/$n/d/f 2>/dev/null) | $(echo $e | tr '\n' ' ')"
done | tee $out/recv-$v.txt
sudo ./zfs list -r -o name,aclscope,mounted r | tee -a $out/recv-$v.txt
sudo dmesg | grep -iE 'VERIFY|PANIC|ASSERT' ; sudo ./zpool destroy r
