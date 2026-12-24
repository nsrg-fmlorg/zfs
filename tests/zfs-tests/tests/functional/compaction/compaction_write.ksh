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
#	Small blocks share sectors, take less space, and can be read back.
#
# STRATEGY:
#	For several pool layouts:
#	1. Write the same files with and without compaction.
#	2. Check that they take less space with it.
#	3. Import the pool again, and check the files and the pool.
#

verify_runnable "global"
log_assert "Small blocks share sectors, and can be read back."
log_onexit compaction_cleanup

function test_write
{
	typeset -i off data all

	compaction_pool "$@"
	log_must zfs create $TESTPOOL/off
	log_must zfs create -o compaction=data $TESTPOOL/data
	log_must zfs create -o compaction=all -o copies=2 $TESTPOOL/all
	mixed_files /$TESTPOOL/off
	save_sums /$TESTPOOL/off
	log_must test "$(compaction_state)" = "enabled"

	log_must cp -r --reflink=never /$TESTPOOL/off/. /$TESTPOOL/data
	sync_pool $TESTPOOL
	log_must test "$(compaction_state)" = "active"
	log_must cp -r --reflink=never /$TESTPOOL/off/. /$TESTPOOL/all
	sync_pool $TESTPOOL

	off=$(get_prop used $TESTPOOL/off)
	data=$(get_prop used $TESTPOOL/data)
	log_note "used: off $off, data $data," \
	    "all, copies=2 $(get_prop used $TESTPOOL/all)"
	log_must test $data -lt $((off * 90 / 100))

	check_pool
	check_sums /$TESTPOOL/data
	check_sums /$TESTPOOL/all
	check_scrub
	compaction_cleanup
}

test_write 1 12
test_write 2 14 mirror
test_write 3 12 raidz1
test_write 5 12 raidz2
test_write 5 12 raidz3
test_write 3 12

log_pass "Small blocks share sectors, and can be read back."
