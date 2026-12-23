#!/bin/ksh -p
# SPDX-License-Identifier: CDDL-1.0
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# https://opensource.org/license/CDDL-1.0.
#

#
# Copyright (c) 2026, Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/tests/functional/approval/approval.kshlib

#
# DESCRIPTION:
#	Every way to lose what is protected is refused without an approval, and
#	leaves everything as it was.
#
# STRATEGY:
#	1. Set up protected data, a hold, an encrypted dataset and a clone.
#	2. Try each operation by command, channel program, receive and rmdir.
#	3. Check that nothing has changed.
#

verify_runnable "global"

log_assert "No way around the approval of a protected dataset"
log_onexit appr_cleanup

appr_setup

FS=$PROT/fs
SNAPDIR=$APPR_DIR/mnt/prot/fs/.zfs/snapshot
typeset key=$APPR_DIR/raw.key zcp=$APPR_DIR/p.zcp admin_snap
log_must dd if=/dev/urandom of=$key bs=32 count=1
log_must zfs create $FS
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/fs/f bs=128k count=8
log_must zfs snapshot $FS@s1
log_must eval "zfs send $FS@s1 > $APPR_DIR/full"
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/fs/f bs=128k count=8
log_must zfs snapshot $FS@s2
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/fs/f bs=128k count=8
log_must zfs create $PROT/orig
log_must zfs snapshot $PROT/orig@old
log_must zfs snapshot $PROT/orig@s1
log_must zfs clone $PROT/orig@s1 $OPEN/clone
log_must zfs create $PROT/plain
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/plain/f bs=128k count=1
log_must zfs create -V 16M $PROT/vol
log_must zfs create -o encryption=on -o keyformat=raw \
    -o keylocation=file://$key $PROT/enc
log_must zfs create -o approval=off -o encryption=on -o keyformat=raw \
    -o keylocation=file://$key $OPEN/enc
log_must zfs create -o approval=on $OPEN/enc/prot
# A stream from @s1 to a snapshot that $FS does not have.
log_must eval "zfs receive $OPEN/copy < $APPR_DIR/full"
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/open/copy/g bs=128k count=8
log_must zfs snapshot $OPEN/copy@other
log_must eval "zfs send -i @s1 $OPEN/copy@other > $APPR_DIR/incr"
log_must zpool checkpoint $APPR_POOL

appr_enroll
typeset sum=$(xxh128digest $APPR_DIR/mnt/prot/fs/f)

appr_refused zfs destroy $FS@s2
appr_refused zfs destroy -d $FS@s2
appr_refused zfs destroy -r $FS
log_must zfs hold keep $FS@s1
appr_refused zfs destroy $PROT/vol
log_must ismounted $FS
appr_refused zfs rollback $FS@s2
appr_refused zfs rollback -r $FS@s1
appr_refused zfs release keep $FS@s1
appr_refused zfs set approval=off $PROT
appr_refused zfs set approval=off $FS
appr_refused zfs inherit approval $PROT
appr_refused zfs inherit -S approval $PROT
appr_refused zfs rename $FS $OPEN/fs
log_mustnot zfs promote $OPEN/clone
appr_refused zfs change-key -o keylocation=file://$key $PROT/enc
appr_refused zfs change-key -o keylocation=file://$key $OPEN/enc
appr_refused zpool destroy $APPR_POOL
appr_refused zpool destroy -f $APPR_POOL
appr_refused zpool checkpoint -d $APPR_POOL
log_must ismounted $FS

appr_refused eval "zfs receive -F $FS < $APPR_DIR/incr"
log_must zfs destroy -r $OPEN/copy
appr_refused eval "zfs receive -F $PROT/plain < $APPR_DIR/full"

cat > $zcp <<-EOF
	args = ...
	err = zfs.sync.destroy(args["argv"][1])
	if err == 0 then error("destroyed") end
	return err
EOF
log_must zfs program $APPR_POOL $zcp $FS@s2
log_must zfs program $APPR_POOL $zcp $PROT/vol
cat > $zcp <<-EOF
	args = ...
	err = zfs.sync.rollback(args["argv"][1])
	if err == 0 then error("rolled back") end
	return err
EOF
log_must zfs unmount $FS
log_must zfs program $APPR_POOL $zcp $FS
cat > $zcp <<-EOF
	args = ...
	err = zfs.sync.promote(args["argv"][1])
	if err == 0 then error("promoted") end
	return err
EOF
log_must zfs program $APPR_POOL $zcp $OPEN/clone
log_must zfs mount $FS

if is_linux; then
	admin_snap=$(cat /sys/module/zfs/parameters/zfs_admin_snapshot)
	log_must eval "echo 1 > /sys/module/zfs/parameters/zfs_admin_snapshot"
	log_mustnot rmdir $SNAPDIR/s2
	log_must eval "echo $admin_snap > \
	    /sys/module/zfs/parameters/zfs_admin_snapshot"
fi

log_must zpool export $APPR_POOL
appr_refused zpool import -d $APPR_DIR --rewind-to-checkpoint $APPR_POOL
log_must zpool import -d $APPR_DIR $APPR_POOL

appr_exists $FS $FS@s1 $FS@s2 $PROT/vol $PROT/enc $PROT/plain \
    $PROT/orig@old $OPEN/clone
log_must test "$(get_prop approval $FS)" = on
log_must test "$(get_prop origin $OPEN/clone)" = $PROT/orig@s1
log_must eval "zfs holds $FS@s1 | grep -q keep"
log_must test "$(xxh128digest $APPR_DIR/mnt/prot/fs/f)" = "$sum"
log_must eval "zpool approval status $APPR_POOL | grep -q 'policy: 2 of 3'"

# Turning the protection on is free, and with it the clone may be promoted.
log_must zfs set approval=on $OPEN/clone
log_must zfs promote $OPEN/clone
appr_refused zfs destroy $OPEN/clone@old
# So is moving something that brings its own protection along.
log_must zfs set approval=on $PROT/vol
log_must zfs rename $PROT/vol $OPEN/vol
appr_refused zfs destroy $OPEN/vol
# Nothing was written since the snapshot, so nothing is lost.
log_must zfs snapshot $FS@s3
log_must zfs rollback $FS@s3

log_pass "There is no way around the approval"
