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
#	Values that can not be satisfied are refused, and so is the property
#	on a snapshot or without the pool feature.
#

verify_runnable "global"
log_onexit snapreserv_cleanup
log_assert "Invalid uses of snapreservation are refused"

fs=$SRPOOL/fs
snapreserv_setup -o feature@snapshot_reservation=disabled
log_must zfs create $fs
log_mustnot zfs set snapreservation=10m $fs
log_must test $(get_prop snapreservation $fs) -eq 0
log_must zpool set feature@snapshot_reservation=enabled $SRPOOL

for value in 2g 18446744073709551615 9223372036854775808 -1 auto abc; do
	log_mustnot zfs set snapreservation=$value $fs
done
log_must test $(get_prop snapreservation $fs) -eq 0
log_must test "$(get_pool_prop feature@snapshot_reservation $SRPOOL)" = enabled

log_must zfs set quota=100m $fs
log_mustnot zfs set snapreservation=200m $fs
log_must zfs set snapreservation=80m $fs
log_mustnot zfs set quota=50m $fs
log_must zfs snapshot $fs@1
log_mustnot zfs set snapreservation=10m $fs@1
check_accounting

log_must zfs create $SRPOOL/child
log_must test $(get_prop snapreservation $SRPOOL/child) -eq 0
check_pool

log_pass "Invalid uses of snapreservation are refused"
