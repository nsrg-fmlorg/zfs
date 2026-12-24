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
#	The sectors that packed blocks share are freed when they should.
#
# STRATEGY:
#	1. Write files, and take a snapshot and clone some blocks.
#	2. Overwrite and remove files, and check the pool, the snapshot and
#	   the cloned blocks each time.
#	3. Remove everything, and check that the feature isn't active any
#	   more and that the space is available again.
#

verify_runnable "global"
log_assert "Shared sectors are freed along with the last block in them."
log_onexit compaction_cleanup

function test_free
{
	compaction_pool "$@"
	typeset -i before=$(get_pool_prop allocated $TESTPOOL)
	log_must zfs create -o compaction=all $TESTPOOL/fs
	typeset dir=/$TESTPOOL/fs

	mixed_files $dir/a
	mixed_files $dir/b
	mixed_files $dir/c
	log_must zfs snapshot $TESTPOOL/fs@snap
	save_sums $dir/a .a
	save_sums $dir/b .b
	log_must cp -r --reflink=always $dir/b $dir/clone
	sync_pool $TESTPOOL
	check_pool

	# Most sectors still have blocks in them after this.
	log_must eval "find $dir/a $dir/b -type f -name '*[a-m]' | xargs rm"
	mixed_files $dir/a
	check_pool
	check_sums $dir/.zfs/snapshot/snap/a .a
	check_sums $dir/clone .b

	log_must zfs destroy $TESTPOOL/fs@snap
	log_must rm -rf $dir/a $dir/b
	sync_a_few
	check_pool
	check_sums $dir/clone .b

	log_must rm -rf $dir/clone
	sync_a_few
	check_pool

	log_must zfs destroy -r $TESTPOOL/fs
	log_must zpool wait -t free $TESTPOOL
	sync_a_few
	log_must test "$(compaction_state)" = "enabled"
	check_pool
	typeset -i after=$(get_pool_prop allocated $TESTPOOL)
	log_note "allocated: $before before, $after after"
	log_must test $after -lt $((before + 2 * 1024 * 1024))
	compaction_cleanup
}

for pct in 10 0 100; do
	log_must set_tunable32 COMPACTION_RECLAIM_PCT $pct
	test_free 1 12
	test_free 3 12 raidz1
done
log_must restore_tunable COMPACTION_RECLAIM_PCT
log_must save_tunable COMPACTION_RECLAIM_PCT

log_pass "Shared sectors are freed along with the last block in them."
