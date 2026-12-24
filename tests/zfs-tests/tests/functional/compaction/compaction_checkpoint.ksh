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
# Copyright (c) 2026 Showta Ishizaki <zakinko@snowrabbit.org>
#

. $STF_SUITE/tests/functional/compaction/compaction.kshlib

#
# DESCRIPTION:
#	Shared sectors that a checkpoint refers to are not reused.
#
# STRATEGY:
#	1. Write files, take a checkpoint, remove the files and write others.
#	2. Rewind to the checkpoint, and check the files.
#	3. Do the same, but discard the checkpoint, and check that the space
#	   of the removed files gets available.
#

verify_runnable "global"
log_assert "Shared sectors in a checkpoint are not reused."
log_onexit compaction_cleanup

compaction_pool 1 12
log_must zfs create -o compaction=all $TESTPOOL/fs
mixed_files /$TESTPOOL/fs/a
save_sums /$TESTPOOL/fs
log_must zpool checkpoint $TESTPOOL
log_must rm -rf /$TESTPOOL/fs/a
mixed_files /$TESTPOOL/fs/b
sync_a_few
mixed_files /$TESTPOOL/fs/c
check_pool
log_must zpool export $TESTPOOL
log_must zpool import -d $COMPACTION_DIR --rewind-to-checkpoint $TESTPOOL
check_sums /$TESTPOOL/fs
check_pool
check_scrub

log_must zpool checkpoint $TESTPOOL
log_must zfs destroy -r $TESTPOOL/fs
log_must zpool wait -t free $TESTPOOL
sync_a_few
log_must test "$(compaction_state)" = "active"
log_must zpool checkpoint -d -w $TESTPOOL
sync_a_few
log_must test "$(compaction_state)" = "enabled"
check_pool

log_pass "Shared sectors in a checkpoint are not reused."
