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

. $STF_SUITE/tests/functional/dedup/dedup_autopause.kshlib

#
# DESCRIPTION:
#	The dedup table is right after a crash, whether dedup was paused, active
#	or about to change.
#
# STRATEGY:
#	1. Keep the pool in a file on another pool, and write unique data and
#	   duplicates in turn, so that dedup keeps being paused and resumed.
#	2. Take snapshots of the outer pool.  Each has the inner pool the way
#	   a power failure at that moment would have left it.
#	3. Import each of these copies, scrub it, and have zdb look for leaks
#	   and wrong reference counts.
#

verify_runnable "global"

OUTER=dedup_autopause_outer
OUTERFILE=$TEST_BASE_DIR/dedup_autopause_outer.img
typeset pid

function cleanup
{
	[[ -n $pid ]] && kill $pid 2>/dev/null && wait $pid 2>/dev/null
	poolexists $DAPOOL && destroy_pool $DAPOOL
	poolexists $OUTER && destroy_pool $OUTER
	rm -f $OUTERFILE
	autopause_cleanup
}

function churn
{
	typeset -i i=0

	while :; do
		((i++))
		dd if=/dev/urandom of=/$DAFS/u bs=1M count=64 status=none
		zpool sync $DAPOOL
		dd if=/$DAFS/u of=/$DAFS/c.$((i % 3)) bs=1M status=none
		dd if=/$DAFS/u of=/$DAFS/d.$((i % 3)) bs=1M status=none
		zpool sync $DAPOOL
		rm -f /$DAFS/c.$(((i + 1) % 3))
	done >/dev/null 2>&1
}

log_onexit cleanup
log_assert "The dedup table is right after a crash while pausing dedup"

autopause_setup
log_must zpool destroy $DAPOOL
log_must set_tunable64 DEDUP_AUTOPAUSE_WINDOW $((32 * 1048576))
log_must truncate -s 8g $OUTERFILE
log_must zpool create -f $OUTER $OUTERFILE
log_must truncate -s 2g /$OUTER/img
log_must zpool create -f -O compression=off -O dedup=on \
    -o dedup_autopause=on $DAPOOL /$OUTER/img
log_must zfs create $DAFS

churn &
pid=$!
typeset -i n
for ((n = 0; n < 6; n++)); do
	log_must sleep 3
	log_must zfs snapshot $OUTER@$n
done
log_must kill $pid
wait $pid
pid=
log_must eval "zpool history -i $DAPOOL | grep -q 'dedup paused'"
log_must eval "zpool history -i $DAPOOL | grep -q 'dedup resumed'"
log_must zpool destroy $DAPOOL

for ((n = 0; n < 6; n++)); do
	log_must zfs clone $OUTER@$n $OUTER/crash$n
	log_must zpool import -f -d /$OUTER/crash$n $DAPOOL
	log_note "dedup_paused: $(get_pool_prop dedup_paused $DAPOOL)"
	log_must zpool scrub -w $DAPOOL
	log_must check_pool_status $DAPOOL "errors" "No known data errors"
	log_must zpool export $DAPOOL
	log_must zdb -e -b -p /$OUTER/crash$n $DAPOOL
done

log_pass "The dedup table is right after a crash while pausing dedup"
