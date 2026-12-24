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
#	Packed blocks are resilvered.
#
# STRATEGY:
#	1. Replace one device after the other, so that nothing is left of
#	   what was written at first.
#	2. Check the files and the pool.
#	3. Do the same with writes while a device is offline, and with a
#	   sequential resilver.
#

verify_runnable "global"
log_assert "Packed blocks are resilvered."
log_onexit compaction_cleanup

function test_replace
{
	typeset opt=$1
	shift

	compaction_pool "$@"
	log_must zfs create -o compaction=all $TESTPOOL/fs
	mixed_files /$TESTPOOL/fs/a
	log_must zpool offline $TESTPOOL $COMPACTION_VDEV.0
	mixed_files /$TESTPOOL/fs/b
	log_must zpool online $TESTPOOL $COMPACTION_VDEV.0
	# The resilver is not started before the next txg.
	sync_a_few
	log_must zpool wait -t resilver $TESTPOOL
	log_must zpool status $TESTPOOL
	save_sums /$TESTPOOL/fs
	check_scrub

	for ((d = 0; d < $1; d++)); do
		log_must truncate -s 512M $COMPACTION_VDEV.new$d
		log_must zpool replace $opt -w $TESTPOOL $COMPACTION_VDEV.$d \
		    $COMPACTION_VDEV.new$d
		log_must rm $COMPACTION_VDEV.$d
	done
	check_scrub
	check_pool
	check_sums /$TESTPOOL/fs
	compaction_cleanup
}

test_replace "" 2 12 mirror
test_replace "-s" 2 12 mirror
test_replace "" 3 12 raidz1
test_replace "" 5 12 raidz2

# Attach a device to one that isn't in a mirror, and expand a RAID-Z vdev.
compaction_pool 1 12
log_must zfs create -o compaction=all $TESTPOOL/fs
mixed_files /$TESTPOOL/fs/a
log_must truncate -s 512M $COMPACTION_VDEV.new
log_must zpool attach -w $TESTPOOL $COMPACTION_VDEV.0 $COMPACTION_VDEV.new
mixed_files /$TESTPOOL/fs/b
save_sums /$TESTPOOL/fs
log_must zpool detach $TESTPOOL $COMPACTION_VDEV.0
log_must rm -rf /$TESTPOOL/fs/a/*a
save_sums /$TESTPOOL/fs
check_scrub
check_pool
check_sums /$TESTPOOL/fs
compaction_cleanup

compaction_pool 3 12 raidz1
log_must zfs create -o compaction=all $TESTPOOL/fs
mixed_files /$TESTPOOL/fs/a
log_must truncate -s 512M $COMPACTION_VDEV.new
log_must zpool attach -w $TESTPOOL raidz1-0 $COMPACTION_VDEV.new
mixed_files /$TESTPOOL/fs/b
log_must eval "find /$TESTPOOL/fs -type f -name '*[a-m]' | xargs rm"
save_sums /$TESTPOOL/fs
check_scrub
check_pool
check_sums /$TESTPOOL/fs

log_pass "Packed blocks are resilvered."
