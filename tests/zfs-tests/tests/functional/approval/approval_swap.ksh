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
#	An approval is for one object and not for its name, nor for something else
#	with the same guid.
#
# STRATEGY:
#	1. Approve the destroy of a snapshot or filesystem.
#	2. Put something else in its place.
#	3. The other thing is still safe, and the approval follows the object.
#

verify_runnable "global"

log_assert "An approval cannot be used for something else"
log_onexit appr_cleanup

appr_setup

FS=$PROT/fs
log_must zfs create $FS
log_must zfs snapshot $FS@s
log_must zfs snapshot $FS@t
log_must eval "zfs send $FS@s | zfs receive $PROT/copy"
appr_enroll

# A received snapshot has the guid of the one that was sent.
log_must test "$(get_prop guid $FS@s)" = "$(get_prop guid $PROT/copy@s)"
appr_grant destroy $PROT/copy@s
appr_refused zfs destroy $FS@s
log_must test "$(appr_status $ID)" = approved

# Exchange the names after the approval.
log_must zfs rename $PROT/copy $PROT/tmp
log_must zfs rename $FS $PROT/copy
log_must zfs rename $PROT/tmp $FS
appr_refused zfs destroy $PROT/copy@s
log_must zfs destroy $FS@s
appr_gone $FS@s
appr_exists $PROT/copy@s $PROT/copy@t

# Something new with the name of something that is gone.
log_must zfs create $PROT/a
log_must zfs create $PROT/b
appr_grant destroy $PROT/a
log_must zfs rename $PROT/a $PROT/c
log_must zfs rename $PROT/b $PROT/a
appr_refused zfs destroy $PROT/a
log_must zfs destroy $PROT/c

# A rollback is for one snapshot, and an approval for one operation.
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/copy/f bs=128k count=1
appr_grant rollback $PROT/copy@s
appr_refused zfs rollback $PROT/copy@t
appr_refused zfs destroy $PROT/copy@s

log_pass "An approval cannot be used for something else"
