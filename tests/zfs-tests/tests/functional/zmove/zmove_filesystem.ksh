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
#	zmove moves a file system that is in use to another pool.
#
# STRATEGY:
#	1. Create a file system with properties, quotas, snapshots and holds
#	2. Move it there and back while it is written to
#	3. Verify that all of it came along, and nothing of zmove is left
#

verify_runnable "global"
log_onexit cleanup_zmove
log_assert "zmove moves a file system in use to another pool"

src=$SRCPOOL/move
dst=$DSTPOOL/move
log_must zfs create -o quota=900M -o refquota=800M -o recordsize=8K \
    -o atime=off -o my:prop="a b" $src
mnt=$(get_prop mountpoint $src)
log_must dd if=/dev/urandom of=$mnt/data bs=1M count=100
log_must cp $mnt/data $mnt/deleted
log_must zfs snapshot $src@one
log_must zfs hold keep $src@one
log_must rm $mnt/deleted
log_must zfs snapshot $src@two
sum=$(xxh128digest $mnt/data)
rm -f $LEDGER
start_writer $mnt/file

for i in 1 2; do
	log_must zmove start -v -t 20 -i 1 $src $dst
	check_writer
	log_must test "$(findmnt -no SOURCE $mnt)" = "$dst"
	log_must test "$(zfs list -Ho name -d 1 -t snapshot $dst | wc -l)" = 2
	log_must test "$(zfs holds -H $dst@one | awk '{print $2}')" = keep
	for p in quota=943718400 refquota=838860800 recordsize=8192 atime=off \
	    my:prop="a b" readonly=off canmount=on mounted=yes; do
		log_must test "$(zfs get -Hpo value ${p%%=*} $dst)" = "${p#*=}"
	done
	log_mustnot eval "zfs get -Ho property,source all $dst |
	    grep org.openzfs.zmove"
	log_must test "$(get_prop readonly $src)" = on
	log_must test "$(get_prop mounted $src)" = no
	log_must zfs release keep $src@one
	log_must zfs destroy -r $src
	t=$src
	src=$dst
	dst=$t
	sleep 1
done

stop_writer
log_must test "$(xxh128digest $mnt/data)" = "$sum"
check_moved $src $mnt/file
log_must cmp $mnt/.zfs/snapshot/one/deleted $mnt/data

# Again, that must not touch what was done since
log_must zfs create $SRCPOOL/again
log_must zmove start $SRCPOOL/again $DSTPOOL/again
log_must zfs snapshot $DSTPOOL/again@new
log_must zfs set quota=100M $DSTPOOL/again
log_must zmove recover $SRCPOOL/again
log_must datasetexists $DSTPOOL/again@new
log_must test "$(get_prop quota $DSTPOOL/again)" = 104857600
log_must test "$(get_prop mounted $DSTPOOL/again)" = yes
log_must test "$(get_prop readonly $SRCPOOL/again)" = on

# One that is not in use, and -D
log_must zfs release keep $src@one
log_must zfs unmount $src
log_must zmove start -D $src $dst
log_mustnot datasetexists $src
log_must zfs mount $dst
log_must dataset_move verify $mnt/file $LEDGER

log_pass "zmove moves a file system in use to another pool"
