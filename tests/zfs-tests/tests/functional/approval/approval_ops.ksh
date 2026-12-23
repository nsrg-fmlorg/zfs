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
#	Every operation that needs an approval works with one, and each approval is
#	good for a single time.
#
# STRATEGY:
#	1. For each operation ask, approve, and do it.
#	2. Check that the approval is used up.
#

verify_runnable "global"

log_assert "Every operation works with an approval, and once"
log_onexit appr_cleanup

appr_setup

FS=$PROT/fs
typeset key=$APPR_DIR/raw.key key2=$APPR_DIR/raw2.key zcp=$APPR_DIR/p.zcp
log_must dd if=/dev/urandom of=$key bs=32 count=1
log_must dd if=/dev/urandom of=$key2 bs=32 count=1
log_must zfs create $FS
log_must zfs create $FS/child
log_must zfs snapshot -r $FS@s1
log_must zfs snapshot -r $FS@s2
log_must zfs snapshot $FS@s3
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/fs/f bs=128k count=8
log_must zfs create -o encryption=on -o keyformat=raw \
    -o keylocation=file://$key $PROT/enc
appr_enroll

# Several in one request.  The rest stays good after the first is used.
appr_grant destroy $FS@s2 $FS/child@s2
log_must zfs destroy $FS@s2
log_must test "$(appr_status $ID)" = approved
log_must zfs destroy $FS/child@s2
log_must test -z "$(appr_status $ID)"

appr_grant -r rollback $FS@s1
log_must zfs rollback -r $FS@s1
appr_gone $FS@s3
log_must test ! -e $APPR_DIR/mnt/prot/fs/f
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/fs/f bs=128k count=1
appr_refused zfs rollback $FS@s1

log_must zfs hold keep $FS@s1
log_must zfs hold other $FS@s1
appr_grant release keep $FS@s1
appr_refused zfs release other $FS@s1
log_must zfs release keep $FS@s1
log_must zfs hold keep $FS@s1
appr_refused zfs release keep $FS@s1
appr_grant release keep $FS@s1
log_must zfs release keep $FS@s1
appr_grant release other $FS@s1
log_must zfs release other $FS@s1

appr_grant change-key $PROT/enc
log_must zfs change-key -o keylocation=file://$key2 $PROT/enc
appr_refused zfs change-key -o keylocation=file://$key $PROT/enc

appr_grant unprotect $FS/child
log_must zfs set approval=off $FS/child
log_must zfs set approval=on $FS/child
appr_refused zfs set approval=off $FS/child
appr_grant unprotect $FS/child
log_must zfs inherit approval $FS/child
appr_grant unprotect $FS/child
log_must zfs rename $FS/child $OPEN/child
log_must zfs rename $OPEN/child $FS/child

# By channel program, which can also only take what was approved.
log_must zfs snapshot $FS@p1
log_must zfs snapshot $FS@p2
appr_grant destroy $FS@p1
cat > $zcp <<-EOF
	args = ...
	local errs = {}
	for i, s in ipairs(args["argv"]) do
		errs[i] = zfs.sync.destroy(s)
	end
	return errs
EOF
log_must zfs program $APPR_POOL $zcp $FS@p1 $FS@p2
appr_gone $FS@p1
appr_exists $FS@p2

# A forced receive takes the snapshots since the base and what was written.
log_must eval "zfs send $FS@s1 | zfs receive $OPEN/copy"
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/open/copy/g bs=128k count=8
log_must zfs snapshot $OPEN/copy@other
log_must eval "zfs send -i @s1 $OPEN/copy@other > $APPR_DIR/incr"
appr_grant rollback $FS@s1
appr_refused eval "zfs receive -F $FS < $APPR_DIR/incr"
appr_exists $FS@p2
appr_grant destroy $FS@p2
log_must eval "zfs receive -F $FS < $APPR_DIR/incr"
appr_gone $FS@p2
appr_exists $FS@other

log_must zpool checkpoint $APPR_POOL
appr_grant discard-checkpoint
log_must zpool checkpoint -d $APPR_POOL
log_must zpool wait -t discard $APPR_POOL
log_must zpool checkpoint $APPR_POOL
appr_refused zpool checkpoint -d $APPR_POOL
log_must zfs create $OPEN/after
appr_grant rewind-checkpoint
log_must zpool export $APPR_POOL
log_must zpool import -d $APPR_DIR --rewind-to-checkpoint $APPR_POOL
appr_gone $OPEN/after
appr_refused zfs destroy -r $FS

appr_grant -r destroy $PROT
log_must zfs destroy -r $PROT
appr_gone $PROT
log_must zfs create -o approval=on $PROT

appr_grant destroy-pool
log_must zpool destroy $APPR_POOL
log_must zpool import -D -f -d $APPR_DIR $APPR_POOL
appr_refused zpool destroy $APPR_POOL

log_pass "Every operation works with an approval, and once"
