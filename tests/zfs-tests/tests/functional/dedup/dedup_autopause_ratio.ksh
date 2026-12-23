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
#	A share of duplicates between the limits for pausing and resuming
#	changes nothing, whichever state dedup is in.  This also has to hold
#	for legacy dedup tables, and with a table that is over its quota.
#
# STRATEGY:
#	1. Pause below 30%, which resumes at 60%.
#	2. Write 45% duplicates and check that dedup stays active.
#	3. Pause it with unique data.
#	4. Write 45% duplicates and check that dedup stays paused.
#	5. Rewrite deduplicated files while paused; they must not take up more
#	   space.
#	6. With a full quota, check that lookups in vain lead to a pause.
#

verify_runnable "global"
log_onexit autopause_cleanup
log_assert "Dedup does not flip between paused and active"

# Write count times 9MB that exists and 11MB that does not.
function write_mixed # file count
{
	typeset -i i

	for ((i = 0; i < $2; i++)); do
		log_must dd if=/$DAFS/base bs=1M count=9 skip=$((i * 9)) \
		    of=/$DAFS/$1 seek=$((i * 20)) conv=notrunc status=none
		log_must dd if=/dev/urandom bs=1M count=11 \
		    of=/$DAFS/$1 seek=$((i * 20 + 9)) conv=notrunc status=none
	done
	sync_da
}

function changes
{
	zpool history -i $DAPOOL | grep -cE 'dedup (paused|resumed)'
}

for feature in enabled disabled; do
	autopause_setup -o feature@fast_dedup=$feature
	log_must set_tunable32 DEDUP_AUTOPAUSE_PCT 30
	write_unique base 90
	log_must zpool set dedup_autopause=on $DAPOOL

	for i in 1 2 3; do
		write_mixed active.$i 8
		check_paused off
	done
	log_must test $(changes) -eq 0

	write_unique u1 160
	check_paused on
	write_unique u2 160
	log_must test $(changes) -eq 1
	for i in 1 2 3; do
		write_mixed paused.$i 8
		check_paused on
	done
	log_must test $(changes) -eq 1

	log_note "Rewrite"
	typeset -i used=$(get_prop used $DAPOOL)
	log_must zfs rewrite /$DAFS/base /$DAFS/active.1
	sync_da
	log_must zpool wait -t free $DAPOOL
	sync_da
	log_must within_tolerance $(get_prop used $DAPOOL) $used \
	    $((8 * 1048576))
	check_da

	autopause_cleanup
done

autopause_setup
write_unique base 32
log_must zpool set dedup_table_quota=1 $DAPOOL
log_must zpool set dedup_autopause=on $DAPOOL
write_unique u1 96
write_unique u2 96
check_paused on
check_da

log_pass "Dedup does not flip between paused and active"
