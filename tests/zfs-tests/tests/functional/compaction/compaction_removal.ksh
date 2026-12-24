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
#	Packed blocks can be read, freed and repaired after the vdev that they
#	were written to has been removed.
#

verify_runnable "global"
log_assert "Packed blocks survive the removal of their vdev."
log_onexit compaction_cleanup

compaction_pool 2 12
log_must zfs create -o compaction=all $TESTPOOL/fs
mixed_files /$TESTPOOL/fs/a
mixed_files /$TESTPOOL/fs/b
log_must zpool remove -w $TESTPOOL $COMPACTION_VDEV.0
log_must rm $COMPACTION_VDEV.0
save_sums /$TESTPOOL/fs
check_pool
check_sums /$TESTPOOL/fs
check_scrub

log_must eval "find /$TESTPOOL/fs -type f -name '*[a-m]' | xargs rm"
mixed_files /$TESTPOOL/fs/c
sync_a_few
save_sums /$TESTPOOL/fs
check_pool
check_sums /$TESTPOOL/fs
check_scrub

log_must zfs destroy -r $TESTPOOL/fs
log_must zpool wait -t free $TESTPOOL
sync_a_few
log_must test "$(compaction_state)" = "enabled"
check_pool

log_pass "Packed blocks survive the removal of their vdev."
