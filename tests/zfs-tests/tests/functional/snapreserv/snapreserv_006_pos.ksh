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
#	The accounting of snapreservation is right after a crash.
#
# STRATEGY:
#	1. Keep the pool in a file on another pool, and change datasets, their
#	   snapshots and their reservations all the time.
#	2. Take snapshots of the outer pool.  Each has the inner pool the way
#	   a power failure at that moment would have left it.
#	3. Import each of these copies, and check the accounting and the data.
#

verify_runnable "global"

OUTER=snapreserv_outer
OUTERFILE=$TEST_BASE_DIR/snapreserv_outer.img
typeset pid

function cleanup
{
	[[ -n $pid ]] && kill $pid 2>/dev/null && wait $pid 2>/dev/null
	poolexists $SRPOOL && destroy_pool $SRPOOL
	poolexists $OUTER && destroy_pool $OUTER
	rm -f $OUTERFILE
}

function churn
{
	typeset -i i=0

	while :; do
		((i++))
		put /$fs/file 8 $((i % 4 * 8))
		zfs snapshot $fs@$i
		zfs set snapreservation=$((i % 5 * 20 + 1))m $fs
		((i % 3 == 0)) && zfs rollback $fs@$i
		((i > 3)) && zfs destroy $fs@$((i - 3))
	done >/dev/null 2>&1
}

log_onexit cleanup
log_assert "snapreservation is right after a crash"

fs=$SRPOOL/fs
log_must truncate -s 4g $OUTERFILE
log_must zpool create -f $OUTER $OUTERFILE
log_must truncate -s 1g /$OUTER/img
log_must zpool create -f -O compression=off $SRPOOL /$OUTER/img
log_must zfs create -o snapreservation=50m $fs

churn &
pid=$!
typeset -i n
for ((n = 0; n < 6; n++)); do
	log_must sleep 2
	log_must zfs snapshot $OUTER@$n
done
log_must kill $pid
wait $pid
pid=
log_must zpool destroy $SRPOOL

for ((n = 0; n < 6; n++)); do
	log_must zfs clone $OUTER@$n $OUTER/crash$n
	log_must zpool import -f -d /$OUTER/crash$n $SRPOOL
	check_accounting
	log_must zpool scrub -w $SRPOOL
	log_must check_pool_status $SRPOOL "errors" "No known data errors"
	log_must zpool export $SRPOOL
	log_must zdb -e -d -p /$OUTER/crash$n $SRPOOL
done

log_pass "snapreservation is right after a crash"
