#!/bin/bash
# Linux: heal.sh with the change, built with assertions.
set -uo pipefail
git config --global advice.detachedHead false
w=$RUNNER_TEMP/w; git worktree add -q --detach $w $TIP && cd $w || exit 1
{ ./autogen.sh && ./configure --prefix=/usr/local --enable-debug && make -j$(nproc) -s &&
    sudo make -s install && sudo ldconfig; } >$RUNNER_TEMP/build.log 2>&1 || { tail -40 $RUNNER_TEMP/build.log; exit 1; }
sudo ./scripts/zfs-helpers.sh -i >/dev/null; sudo ./scripts/zfs.sh || exit 1
cat /sys/module/zfs/version
sudo env PATH=/usr/local/sbin:/usr/local/bin:$PATH sh $GITHUB_WORKSPACE/.github/af/heal.sh 2>&1 | tee $RUNNER_TEMP/heal.txt; r=$?
sudo dmesg | grep -E 'VERIFY|PANIC|BUG:|WARNING:' | head
exit $r
