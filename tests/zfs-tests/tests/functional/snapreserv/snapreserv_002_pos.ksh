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
# Copyright (c) 2026 by Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/snapreserv/snapreserv.kshlib

#
# DESCRIPTION:
#	Snapshots can be taken and their data overwritten in a full pool as
#	long as snapreservation is not consumed, and nothing else can use it.
#
# STRATEGY:
#	1. In a full pool, check that a snapshot fails without a reservation.
#	2. Fill a pool with one from another dataset, a child, and the dataset.
#	3. Take a snapshot and overwrite data.
#	4. Check that the dataset itself did not grow into the reservation.
#	5. Delete files held by the snapshot and use the space again.
#

verify_runnable "global"
log_onexit snapreserv_cleanup
log_assert "snapreservation works when the pool is full"

fs=$SRPOOL/fs
snapreserv_setup
log_must zfs create $fs
log_must zfs create $fs/child
log_must zfs create $SRPOOL/other
log_must put /$fs/file 100
log_must put /$fs/file2 50
log_must put /$fs/spare 10

log_note "Without a reservation"
log_must fill /$SRPOOL/other/file
log_mustnot zfs snapshot $fs@1
log_must rm /$SRPOOL/other/file
sync_pool $SRPOOL true

log_note "With a reservation"
log_must zfs set snapreservation=200m $fs
log_must fill /$SRPOOL/other/file
log_must fill /$fs/child/file
log_must fill /$fs/file3
check_accounting
log_must test $(get_prop usedbysnapreservation $fs) -eq $((200 * MB))
log_mustnot zfs snapshot $SRPOOL/other@1
log_mustnot zfs snapshot -r $fs@1

log_must zfs snapshot $fs@1
typeset sum=$(xxh128digest /$fs/file)
log_note "10MB are enough to overwrite 100MB"
log_must zfs destroy $fs@1
log_must rm /$fs/spare
sync_pool $SRPOOL true
log_must zfs snapshot $fs@1
log_must overwrite /$fs/file 100
check_accounting
log_must within_tolerance $(get_prop usedbysnapshots $fs) $((100 * MB)) \
    $((2 * MB))
log_must test "$(xxh128digest /$fs/.zfs/snapshot/1/file)" = "$sum"

log_note "New data must not use the reservation"
typeset -i used0=$(get_prop used $fs)
log_must fill /$fs/file3
typeset -i used1=$(get_prop used $fs)
log_must test $((used1 - used0)) -le $((12 * MB))
log_must test $(get_prop usedbysnapreservation $fs) -ge $((90 * MB))

log_note "Files held by the snapshot give their space back"
log_must rm /$fs/file2
sync_pool $SRPOOL true
log_must within_tolerance $(get_prop usedbysnapshots $fs) $((150 * MB)) \
    $((2 * MB))
log_must overwrite /$fs/file4 35
check_accounting

log_note "Destroying works, and the pool is sound"
log_must rm /$SRPOOL/other/file
log_must zfs destroy $fs@1
check_pool

log_pass "snapreservation works when the pool is full"
