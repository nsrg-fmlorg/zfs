#!/bin/bash
#
# On the Ubuntu runner, in a checkout of zakinko/zfs: build and load
# this OpenZFS against the runner's kernel, install Samba from the
# distribution, run probe.sh.
#
set -ux
HERE=$1
OUT=$RUNNER_TEMP/out
mkdir -p $OUT
git log -1 --format='zfs %H %s' | tee $OUT/versions.txt
./autogen.sh >$OUT/autogen.log 2>&1
./configure --prefix=/usr/local --with-config=all >$OUT/configure.log 2>&1 || exit 1
make -j$(nproc) >$OUT/build.log 2>&1 || { tail -50 $OUT/build.log; exit 1; }
sudo make install >$OUT/install.log 2>&1 || exit 1
sudo ldconfig
sudo ./scripts/zfs.sh || exit 1
cat /sys/module/zfs/version | sed 's/^/module /' | tee -a $OUT/versions.txt
sudo systemctl stop smbd nmbd samba-ad-dc 2>/dev/null
ls /usr/lib/x86_64-linux-gnu/samba/vfs/ | tee -a $OUT/versions.txt
sudo PY=python3 sh $HERE/probe.sh linux $OUT $HERE
# ksmbd is left out: its tree connects failed on this runner (run 6)
sudo chmod -R a+rX $OUT
cat $OUT/probe.txt
