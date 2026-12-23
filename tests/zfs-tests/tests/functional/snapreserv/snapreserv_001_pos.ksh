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
#	The unused part of snapreservation is charged to the dataset, and is
#	consumed by the space used by snapshots.
#
# STRATEGY:
#	1. Set snapreservation and check that the space is taken.
#	2. Overwrite data held by a snapshot, and check that the space used by
#	   the dataset does not change until the reservation is consumed.
#	3. Destroy the snapshots and check that the reservation is filled up.
#	4. Remove it and check that the feature is no longer active.
#

verify_runnable "global"
log_onexit snapreserv_cleanup
log_assert "snapreservation is charged for and consumed by snapshots"

fs=$SRPOOL/fs
snapreserv_setup
log_must zfs create $fs
log_must test "$(get_pool_prop feature@snapshot_reservation $SRPOOL)" = enabled

typeset -i avail0=$(get_prop available $fs)
log_must zfs set snapreservation=100m $fs
log_must test "$(get_pool_prop feature@snapshot_reservation $SRPOOL)" = active
check_accounting
typeset -i avail1=$(get_prop available $fs)
log_must within_tolerance $((avail0 - avail1)) $((100 * MB)) $((2 * MB))

log_must put /$fs/file 80
check_accounting
log_must zfs snapshot $fs@1
typeset -i used0=$(get_prop used $fs)
log_must put /$fs/file 60
check_pool
log_must within_tolerance $(get_prop usedbysnapshots $fs) $((60 * MB)) $MB
log_must within_tolerance $(get_prop used $fs) $used0 $MB

log_note "Use more than the reservation"
log_must zfs snapshot $fs@2
log_must put /$fs/file 80
check_pool
log_must test $(get_prop usedbysnapreservation $fs) -eq 0
log_must within_tolerance $(get_prop used $fs) $((used0 + 40 * MB)) $((2 * MB))

log_note "Change it while snapshots use it"
for size in 200m 10m 150m; do
	log_must zfs set snapreservation=$size $fs
	check_accounting
done

log_must zfs destroy $fs@1
check_accounting
log_must zfs destroy $fs@2
check_pool
log_must test $(get_prop usedbysnapreservation $fs) -ge $((149 * MB))

log_must zfs set snapreservation=none $fs
check_pool
log_must test "$(get_pool_prop feature@snapshot_reservation $SRPOOL)" = enabled

log_must zfs set snapreservation=50m $fs
log_must zfs destroy $fs
log_must test "$(get_pool_prop feature@snapshot_reservation $SRPOOL)" = enabled
check_pool

log_pass "snapreservation is charged for and consumed by snapshots"
