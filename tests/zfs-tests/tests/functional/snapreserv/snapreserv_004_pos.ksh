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
#	snapreservation is sent with the properties, can be overridden, and
#	stays correct when incremental streams are received.
#

verify_runnable "global"
log_onexit snapreserv_cleanup
log_assert "snapreservation works with send and receive"

fs=$SRPOOL/fs
stream=$TEST_BASE_DIR/snapreserv.stream
snapreserv_setup
log_must zfs create -o snapreservation=50m $fs
log_must put /$fs/file 40
log_must zfs snapshot $fs@1
log_must put /$fs/file 30
log_must zfs snapshot $fs@2
log_must rm /$fs/file
log_must zfs snapshot $fs@3

log_must eval "zfs send -p $fs@1 >$stream.1"
log_must eval "zfs send -i @1 $fs@2 >$stream.2"
log_must eval "zfs send -i @2 $fs@3 >$stream.3"

log_must eval "zfs receive -u $SRPOOL/recv <$stream.1"
log_must test $(get_prop snapreservation $SRPOOL/recv) -eq $((50 * MB))
check_accounting
log_must eval "zfs receive -u $SRPOOL/recv <$stream.2"
check_accounting
log_must zfs mount $SRPOOL/recv
log_must put /$SRPOOL/recv/file 10
log_must eval "zfs receive -F $SRPOOL/recv <$stream.3"
check_pool
log_must zfs rollback -r $SRPOOL/recv@1
check_pool

log_must eval "zfs receive -u -x snapreservation $SRPOOL/recv2 <$stream.1"
log_must test $(get_prop snapreservation $SRPOOL/recv2) -eq 0
log_must eval "zfs receive -u -o snapreservation=10m $SRPOOL/recv3 <$stream.1"
log_must test $(get_prop snapreservation $SRPOOL/recv3) -eq $((10 * MB))
check_pool

log_must eval "zfs send -R $fs@3 >$stream"
log_must eval "zfs receive -u $SRPOOL/recv4 <$stream"
log_must test $(get_prop snapreservation $SRPOOL/recv4) -eq $((50 * MB))
check_pool

log_pass "snapreservation works with send and receive"
