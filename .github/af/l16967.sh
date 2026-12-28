#!/bin/bash
# l16967.sh REV BACK: REV on top of openzfs/zfs#16967, where Linux can set and
# read NFSv4 ACLs, with dir.sh for acltype=nfsv4 and posix (and back.c).
set -uo pipefail
out=$RUNNER_TEMP/out; mkdir -p $out; w=$RUNNER_TEMP/w; af=$PWD/.github/af
git config --global user.name ci; git config --global user.email ci@localhost
gcc -Wall -o $RUNNER_TEMP/as $af/as.c && gcc -Wall -o $RUNNER_TEMP/setacl $af/fu-lx-setacl.c && gcc -Wall -O1 -o $RUNNER_TEMP/back $af/back.c && gcc -D_GNU_SOURCE -Wall -Wextra -O1 -o $RUNNER_TEMP/full $af/full.c || exit 1
git worktree add -q --detach $w $PR16967 && cd $w && git merge -q --no-edit -X ours $1 || exit 1
perl -0pi -e 's/(zfs_acl_chmod\(S_ISDIR\(mode\), mode, B_TRUE,\s*[^;]*?,\s*)(\w+\);)/$1B_FALSE, B_FALSE, 0, 0, $2/' module/os/linux/zfs/zfs_acl.c
# without the hunk that keeps the mode, to see that it is needed
[ "${3-}" = nomode ] && perl -0pi -e 's/zfsvfs->z_acl_type == ZFS_ACLTYPE_POSIX\)\s*zp->z_mode = ZTOI\(zp\)->i_mode = new_mode;/B_FALSE)\n\t\t\t(void) new_mode;/' module/os/linux/zfs/zfs_vnops_os.c
# the merge prefers the other side where both add includes
for h in dmu_objset dsl_dataset spa zfeature; do
	grep -q "sys/$h.h" module/os/linux/zfs/zfs_acl.c || sed -i "0,/#include <sys\/dmu.h>/s//&\n#include <sys\/$h.h>/" module/os/linux/zfs/zfs_acl.c
done
[ "${3-}" = stored ] && { python3 $af/stored-patch.py || exit 1; }
git diff $1 HEAD -- module/os/linux/zfs/zfs_acl.c > $out/merge.diff
git diff | grep '^[+-]'
{ ./autogen.sh && ./configure --enable-debug --with-config=all && make -j$(nproc) -s; } >$out/build.log 2>&1 || { grep -B2 -A8 'error:' $out/build.log | head -60; tail -20 $out/build.log; exit 1; }
sudo ./scripts/zfs-helpers.sh -i >/dev/null; sudo ./scripts/zfs.sh || exit 1; cat /sys/module/zfs/version
mkdir -p $RUNNER_TEMP/vd; truncate -s 1G $RUNNER_TEMP/vd/a
chmod a+rx $HOME
Z="sudo env PATH=$w:$PATH AS=$RUNNER_TEMP/as SETACL=$RUNNER_TEMP/setacl VD=$RUNNER_TEMP/vd"
$Z zpool create -f -O mountpoint=/z z $RUNNER_TEMP/vd/a && sudo chmod 755 /z || exit 1
if [ "${3-}" = stored ]; then
	$Z zfs create -o acltype=nfsv4 -o aclmode=full z/s; sudo chmod 755 /z/s
	sudo python3 $af/stored.py /z/s $RUNNER_TEMP/as; r=$?
	$Z zpool destroy z; sudo dmesg | grep -iE 'VERIFY|PANIC|ASSERT|BUG:|WARNING:' | head
	exit $r
fi
r=0
for m in keepdeny full; do for t in nfsv4 posix; do
	$Z zfs create z/$m-$t; $Z sh $af/dir.sh z/$m-$t /z/$m-$t $t $m 2>&1 | tee $out/dir-$m-$t.txt
	tail -1 $out/dir-$m-$t.txt | grep -q ' 0 bad' || r=1
	done
	$Z zfs create -o acltype=nfsv4 -o aclmode=$m -o sync=disabled z/b$m; sudo $RUNNER_TEMP/back /z/b$m 4 2>&1 | tee $out/back-$m.txt
done
$Z zfs create -o acltype=nfsv4 -o aclmode=full -o sync=disabled z/f; sudo $RUNNER_TEMP/full /z/f 2>&1 | tee $out/full.txt
grep -q '^full: 0 bad' $out/full.txt || r=1
$Z RUNNER_TEMP=$RUNNER_TEMP sh $af/replay.sh $RUNNER_TEMP/vd 2>&1 | tee $out/replay.txt; grep -q "^replay: 0 bad" $out/replay.txt || r=1
$Z sh $af/setid.sh $RUNNER_TEMP/vd 2>&1 | tee $out/setid.txt; grep -q "^setid: 0 bad" $out/setid.txt || r=1
$Z zpool get feature@acl_limit,feature@aclmode_keepdeny z
$Z zpool destroy z; sudo dmesg | grep -iE 'VERIFY|PANIC|ASSERT|BUG:|WARNING:' | head
exit $r
