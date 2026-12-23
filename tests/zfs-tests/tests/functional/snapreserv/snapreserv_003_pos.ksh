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
#	snapreservation stays correct over clone, promote, rollback, rename,
#	quota, reservation and refreservation, and with volumes.
#

verify_runnable "global"
log_onexit snapreserv_cleanup
log_assert "snapreservation works along with other dataset operations"

fs=$SRPOOL/fs
snapreserv_setup
log_must zfs create $fs
log_must zfs create $SRPOOL/parent

log_note "Rollback gives snapshot space back to the reservation"
log_must zfs set snapreservation=100m $fs
log_must put /$fs/file 60
log_must zfs snapshot $fs@1
log_must rm /$fs/file
check_accounting
log_must test $(get_prop usedbysnapreservation $fs) -le $((41 * MB))
log_must put /$SRPOOL/fill 1
log_must fill /$SRPOOL/fill
log_mustnot zfs rollback $fs@1
log_must rm /$SRPOOL/fill
sync_pool $SRPOOL true
log_must zfs rollback $fs@1
log_must zpool wait -t free $SRPOOL
check_accounting
log_must test $(get_prop usedbysnapreservation $fs) -ge $((99 * MB))

log_note "Promote moves the snapshots, not the reservation"
log_must put /$fs/file 60
log_must zfs clone $fs@1 $SRPOOL/clone
log_must zfs set snapreservation=30m $SRPOOL/clone
check_accounting
log_must zfs promote $SRPOOL/clone
check_pool
log_must test $(get_prop snapreservation $fs) -eq $((100 * MB))
log_must test $(get_prop snapreservation $SRPOOL/clone) -eq $((30 * MB))
log_must zfs promote $fs
check_pool

log_note "Not enough space to fill the reservation up on promote"
log_must fill /$SRPOOL/fill
log_mustnot zfs promote $SRPOOL/clone
check_accounting
log_must rm /$SRPOOL/fill
sync_pool $SRPOOL true
log_must zfs destroy $SRPOOL/clone

log_note "Rename below another parent, with quotas and reservations"
log_must zfs set quota=50m $SRPOOL/parent
log_mustnot zfs rename $fs $SRPOOL/parent/fs
log_must zfs set quota=400m $SRPOOL/parent
log_must zfs rename $fs $SRPOOL/parent/fs
fs=$SRPOOL/parent/fs
check_accounting
log_mustnot zfs set snapreservation=600m $fs
log_must zfs set reservation=300m $fs
log_must zfs set refreservation=80m $fs
check_accounting
log_must put /$fs/file 50
log_must zfs snapshot $fs@2
log_must put /$fs/file 50
check_accounting
log_must zfs destroy $fs@2
check_accounting
log_must zfs set refreservation=none $fs
log_must zfs set reservation=none $fs
check_pool
log_mustnot zfs inherit snapreservation $fs
log_must zfs set snapreservation=none $fs
log_must test $(get_prop snapreservation $fs) -eq 0
check_accounting

log_note "Volumes"
vol=$SRPOOL/vol
log_must zfs create -s -V 64m -o snapreservation=40m $vol
block_device_wait $ZVOL_DEVDIR/$vol
log_must dd if=/dev/urandom of=$ZVOL_DEVDIR/$vol bs=1M count=32 status=none
log_must zfs snapshot $vol@1
log_must dd if=/dev/urandom of=$ZVOL_DEVDIR/$vol bs=1M count=32 status=none
check_accounting
log_must test $(get_prop usedbysnapreservation $vol) -le $((10 * MB))
log_must zfs rollback $vol@1
check_accounting

log_must zfs destroy -r $vol
log_must zfs destroy -r $SRPOOL/parent
check_pool
log_must test "$(get_pool_prop feature@snapshot_reservation $SRPOOL)" = enabled

log_pass "snapreservation works along with other dataset operations"
