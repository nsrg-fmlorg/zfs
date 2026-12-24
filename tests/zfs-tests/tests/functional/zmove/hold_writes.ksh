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
# https://www.illumos.org/license/CDDL.
#

#
# Copyright (c) 2026, Showta Ishizaki
#

. $STF_SUITE/tests/functional/zmove/zmove.kshlib

#
# DESCRIPTION:
#	Writes to a dataset can be held back.  They are neither lost nor do they
#	fail, reads go on, and it ends with the process that asked for it.
#
# STRATEGY:
#	1. Hold the writes to a file system and a volume that are written to
#	2. Verify that nothing gets modified, but that it can be read, that a
#	   snapshot can be taken, and that nobody else can hold them
#	3. Kill the one who holds them, and verify that the writer goes on
#	4. Make the file system read-only and writable again while writes to it
#	   are held, and verify that the writer does not notice
#

verify_runnable "global"
log_onexit cleanup_zmove
log_assert "Writes are held as long as a process wants it"

fs=$SRCPOOL/hold
vol=$SRCPOOL/holdvol
log_must zfs create $fs
log_must zfs create -V 64M $vol
block_device_wait /dev/zvol/$vol

for ds in $fs $vol; do
	target=/$fs/file
	[[ $ds == $vol ]] && target=/dev/zvol/$vol
	rm -f $LEDGER
	start_writer $target

	dataset_move hold $ds >$TEST_BASE_DIR/zmove.held 2>&1 &
	HPID=$!
	log_must wait_for_held
	log_mustnot timeout 10 dataset_move hold $ds

	log_must zfs snapshot $ds@a
	log_must timeout 20 dd if=$target of=/dev/null bs=1M count=4
	sleep 2
	log_must zpool sync $SRCPOOL
	log_must zfs snapshot $ds@b
	log_must test "$(get_prop written $ds@b)" -eq 0
	check_writer

	# The mount can't change, but that is not all there is to it.
	zfs set -u readonly=on $ds
	sleep 1
	zfs set -u readonly=off $ds

	release_writes
	sleep 1
	log_must zpool sync $SRCPOOL
	log_mustnot test "$(get_prop written $ds)" -eq 0
	stop_writer
	log_must dataset_move verify $target $LEDGER
done

# Those who wait get an error if it has become read-only.
rm -f $LEDGER
start_writer /$fs/file2
dataset_move hold $fs >$TEST_BASE_DIR/zmove.held 2>&1 &
HPID=$!
log_must wait_for_held
zfs set -u readonly=on $fs
release_writes
pid=$WPID
WPID=
wait $pid && log_fail "the writer did not notice"
log_must grep -q "Read-only file system" $WLOG
log_must grep -q " $(get_prop mountpoint $fs) zfs ro," /proc/mounts
log_must zfs set readonly=off $fs
log_must touch /$fs/other

log_pass "Writes are held as long as a process wants it"
