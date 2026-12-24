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
#	A mounted file system can continue on another dataset that holds the
#	same, without those who use it noticing.
#
# STRATEGY:
#	1. Write to a file system, and copy it to another pool
#	2. Hold the writes, copy the rest, and switch
#	3. Verify that the writer goes on, now in the other pool, that the file
#	   system ID and file handles stay, and that it survives an import
#

verify_runnable "global"
log_onexit cleanup_zmove
log_assert "A mounted file system can be switched to a copy"

src=$SRCPOOL/switch
dst=$DSTPOOL/switch
log_must zfs create -o mountpoint=$TEST_BASE_DIR/zmove.mnt $src
mnt=$TEST_BASE_DIR/zmove.mnt
rm -f $LEDGER
start_writer $mnt/file
log_must eval "echo before >$mnt/open"
exec 9<$mnt/open
exec 8>>$mnt/open
fsid=$(stat -f -c %i $mnt)
inode=$(stat -c %i:%s $mnt/open)

log_must zfs snapshot $src@first
log_must eval "zfs send $src@first | zfs recv -u -o readonly=on \
    -o canmount=noauto -o mountpoint=$mnt $dst"

for round in 1 2 3; do
	hold_and_copy $src $dst
	log_must dataset_move switch $src $dst readonly=0 canmount=1 a:b=c
	release_writes
	log_must test "$(findmnt -no SOURCE $mnt)" = "$dst"
	log_must test "$(get_prop mounted $src)" = no
	log_must test "$(get_prop mounted $dst)" = yes
	log_must test "$(get_prop a:b $dst)" = c
	log_must test "$(stat -f -c %i $mnt)" = "$fsid"
	log_must test "$(stat -c %i:%s $mnt/open)" = "$inode"

	# And back, for which the other one has to be the copy.
	log_must zfs set -u readonly=on canmount=noauto $src
	log_must zfs rename $src@held $src@held$round
	log_must zfs rename $dst@held $dst@held$round
	t=$src
	src=$dst
	dst=$t
	sleep 1
done

print -u8 after
exec 8>&-
log_must test "$(cat <&9)" = "before
after"
exec 9<&-
stop_writer
check_moved $src $mnt/file
log_must test "$(stat -f -c %i $mnt)" = "$fsid"
log_must zpool scrub -w $SRCPOOL
log_must check_pool_status $SRCPOOL "errors" "No known data errors"

log_pass "A mounted file system can be switched to a copy"
