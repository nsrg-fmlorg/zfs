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
#	The policy and the approvals survive an export, a crash and a scrub, and an
#	approval that was used does not come back.
#
# STRATEGY:
#	1. Approve something and export and import the pool.
#	2. Take an image of the disk before and after it is used.
#	3. Import the images as after a crash.
#	4. Check the pool with scrub and zdb, and replicate a protected tree.
#

verify_runnable "global"

log_assert "Approvals and their use are on disk together"
log_onexit appr_cleanup

appr_setup

function crash_import # image
{
	log_must zpool export $APPR_POOL
	log_must mkdir -p $APPR_DIR/crash
	log_must mv $APPR_VDEV $APPR_DIR/saved
	log_must mv $1 $APPR_DIR/crash/vdev
	log_must zpool import -f -d $APPR_DIR/crash $APPR_POOL
}

function crash_done
{
	log_must zpool export $APPR_POOL
	log_must rm -f $APPR_DIR/crash/vdev
	log_must mv $APPR_DIR/saved $APPR_VDEV
	log_must zpool import -d $APPR_DIR $APPR_POOL
}

log_must zfs create $PROT/fs
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/fs/f bs=128k count=8
log_must zfs snapshot $PROT/fs@s
log_must zfs snapshot $PROT/fs@t
appr_enroll

appr_grant destroy $PROT/fs@s
typeset id=$ID
log_must zpool export $APPR_POOL
log_must zpool import -d $APPR_DIR $APPR_POOL
appr_refused zfs destroy $PROT/fs@t
log_must test "$(appr_status $id)" = approved

# No sync here: the command is done when its txg is on disk.
log_must mkdir $APPR_DIR/img
log_must zpool sync $APPR_POOL
log_must cp $APPR_VDEV $APPR_DIR/img/before
log_must zfs destroy $PROT/fs@s
log_must cp $APPR_VDEV $APPR_DIR/img/after

crash_import $APPR_DIR/img/after
appr_gone $PROT/fs@s
log_must test -z "$(appr_status $id)"
crash_done
crash_import $APPR_DIR/img/before
appr_exists $PROT/fs@s
log_must test "$(appr_status $id)" = approved
log_must zfs destroy $PROT/fs@s
crash_done

# A stream carries the property, but neither the policy nor the approvals.
log_must zfs set approval=on $PROT/fs
appr_grant destroy $PROT/fs@t
log_must eval "zfs send -R $PROT/fs@t | zfs receive -u $OPEN/repl"
log_must test "$(get_prop approval $OPEN/repl)" = on
appr_refused zfs destroy $OPEN/repl@t
log_must zfs destroy $PROT/fs@t

appr_ask request $APPR_POOL destroy $PROT/fs
log_must zpool scrub -w $APPR_POOL
log_must check_pool_status $APPR_POOL "errors" "No known data errors"
log_must zpool export $APPR_POOL
log_must zdb -e -p $APPR_DIR -bcc $APPR_POOL
log_must zpool import -d $APPR_DIR -o readonly=on $APPR_POOL
log_must zpool approval status $APPR_POOL
log_mustnot zpool approval cancel $APPR_POOL $ID
log_must zpool export $APPR_POOL
log_must zpool import -d $APPR_DIR $APPR_POOL
log_must zpool approval cancel $APPR_POOL $ID

log_pass "Approvals and their use are on disk together"
