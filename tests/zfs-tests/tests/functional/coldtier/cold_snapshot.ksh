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
# Copyright (c) 2026, Showta Ishizaki
#

# DESCRIPTION:
#	Snapshots, clones and send streams are not affected by a move.
#
# STRATEGY:
#	1. Move a file that a snapshot shares.  Both must read the same, and
#	   the snapshot keeps its copy until it is destroyed.
#	2. The next incremental stream must not have the moved data, and
#	   must apply to a pool that knows nothing of the move.
#	3. With -S and -C, shared blocks stay.
#	4. A full stream of cold data can be received.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

function cleanup
{
	datasetexists $TESTPOOL/cold_recv &&
	    destroy_dataset $TESTPOOL/cold_recv -r
	cold_cleanup
	poolexists $TESTPOOL && destroy_pool $TESTPOOL
}

log_assert "Snapshots and send streams are not affected by a move"
log_onexit cleanup

typeset -i M=$((1024 * 1024))

cold_setup
default_setup_noexit $DISKS
cold_file a
typeset sum=$(xxh128digest $COLD_MNT/a)
log_must zfs snapshot $COLD_FS@1
log_must eval "zfs send $COLD_FS@1 >$COLD_DIR/full"
log_must eval "zfs receive -u $TESTPOOL/cold_recv <$COLD_DIR/full"

# Shared with the snapshot, so nothing would be gained.
log_must zfs rewrite -P -S -T cold $COLD_MNT/a
cold_between $(cold_alloc) 0 $M

log_must zfs rewrite -P -T cold $COLD_MNT/a
cold_settle
cold_between $(cold_alloc) $((16 * M)) $((17 * M))
cold_between $(cold_alloc $COLD_DIR/normal) $((16 * M)) $((22 * M))
cold_drop_cache
cold_check a $sum
cold_check .zfs/snapshot/1/a $sum

log_must zfs snapshot $COLD_FS@2
log_must eval "zfs send -i @1 $COLD_FS@2 >$COLD_DIR/incr"
cold_between $(stat_size $COLD_DIR/incr) 1 $M
log_must eval "zfs receive -u $TESTPOOL/cold_recv <$COLD_DIR/incr"
log_must eval "zfs send $COLD_FS@2 >$COLD_DIR/full2"
log_must eval "zfs receive -u $TESTPOOL/cold_recv/full2 <$COLD_DIR/full2"
for fs in cold_recv cold_recv/full2; do
	cold_mount $TESTPOOL/$fs $COLD_DIR/recv
	log_must test "$(xxh128digest $COLD_DIR/recv/a)" = "$sum"
	log_must zfs unmount $TESTPOOL/$fs
done

log_must zfs destroy $COLD_FS@1
cold_settle
cold_between $(cold_alloc $COLD_DIR/normal) 0 $((6 * M))
log_must rm $COLD_MNT/a
cold_settle
cold_between $(cold_alloc) $((16 * M)) $((17 * M))
cold_check .zfs/snapshot/2/a $sum
log_must zfs rollback $COLD_FS@2
cold_check a $sum
log_must zfs destroy $COLD_FS@2

# A block with two references can't move as one.  Its copy goes.
cold_file b
sum=$(xxh128digest $COLD_MNT/b)
log_must clonefile -f $COLD_MNT/b $COLD_MNT/c
sync_pool $COLD_POOL
typeset before=$(cold_alloc)
log_must zfs rewrite -P -C -T cold $COLD_MNT/c
cold_between $(cold_alloc) $((before - M)) $((before + M))
log_must zfs rewrite -P -T cold $COLD_MNT/c
cold_drop_cache
cold_check b $sum
cold_check c $sum

# And a clone of a cold block is just a reference to it.
log_must clonefile -f $COLD_MNT/c $COLD_MNT/d
sync_pool $COLD_POOL
log_must rm $COLD_MNT/c
cold_settle
cold_drop_cache
cold_check d $sum

log_must zpool export $COLD_POOL
log_must zdb -bcc -e -p $COLD_DIR $COLD_POOL

log_pass "Snapshots and send streams are not affected by a move"
