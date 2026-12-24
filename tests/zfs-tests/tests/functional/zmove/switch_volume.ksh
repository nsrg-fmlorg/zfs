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
#	An open volume can continue on another dataset that holds the same,
#	without those who use it noticing.
#
# STRATEGY:
#	1. Write to a volume, and copy it to another pool
#	2. Hold the writes, copy the rest, and switch
#	3. Verify that the writer goes on, now in the other pool, on the same
#	   device, and that it survives an import
#

verify_runnable "global"
log_onexit cleanup_zmove
log_assert "An open volume can be switched to a copy"

src=$SRCPOOL/switchvol
dst=$DSTPOOL/switchvol
log_must zfs create -V 64M $src
block_device_wait /dev/zvol/$src
dev=$(readlink -f /dev/zvol/$src)
rm -f $LEDGER
start_writer $dev

log_must zfs snapshot $src@first
log_must eval "zfs send $src@first | zfs recv -u -o readonly=on \
    -o volmode=none $dst"

for round in 1 2 3; do
	hold_and_copy $src $dst
	log_must dataset_move switch $src $dst readonly=0 volmode=0
	release_writes
	log_must zfs set readonly=on volmode=none $src
	block_device_wait /dev/zvol/$dst
	log_must test "$(readlink -f /dev/zvol/$dst)" = "$dev"
	log_must zfs rename $src@held $src@held$round
	log_must zfs rename $dst@held $dst@held$round
	t=$src
	src=$dst
	dst=$t
	sleep 1
done

stop_writer
check_moved $src /dev/zvol/$src
log_must zpool scrub -w $SRCPOOL
log_must check_pool_status $SRCPOOL "errors" "No known data errors"

log_pass "An open volume can be switched to a copy"
