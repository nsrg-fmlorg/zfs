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
#	A cold vdev stays one when its shape changes.
#
# STRATEGY:
#	1. Attach a disk to the cold vdev, and detach the first one.  Data must
#	   still move there, also after an import.
#	2. Split a pool of mirrors.  Both pools must have all the data.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

function cleanup
{
	poolexists ${COLD_POOL}2 && destroy_pool ${COLD_POOL}2
	cold_cleanup
}

log_assert "A cold vdev can be a mirror, and split"
log_onexit cleanup

typeset -i M=$((1024 * 1024))

cold_setup
cold_file a
typeset sum=$(xxh128digest $COLD_MNT/a)
log_must zfs rewrite -P -T cold $COLD_MNT/a
log_must truncate -s 512m $COLD_DIR/normal2 $COLD_DIR/cold2 $COLD_DIR/cold3
log_must zpool attach -w $COLD_POOL $COLD_DIR/normal $COLD_DIR/normal2
log_must zpool attach -w $COLD_POOL $COLD_DIR/cold $COLD_DIR/cold2
log_must zpool detach $COLD_POOL $COLD_DIR/cold
log_must zpool export $COLD_POOL
log_must rm $COLD_DIR/cold
log_must zpool import -d $COLD_DIR $COLD_POOL
cold_check a $sum
cold_file b
typeset sumb=$(xxh128digest $COLD_MNT/b)
log_must zfs rewrite -P -T cold $COLD_MNT/b
cold_between $(cold_alloc $COLD_DIR/cold2) $((32 * M)) $((33 * M))

log_must zpool attach -w $COLD_POOL $COLD_DIR/cold2 $COLD_DIR/cold3
log_must zpool split $COLD_POOL ${COLD_POOL}2
log_must zpool export $COLD_POOL
log_must zpool import -d $COLD_DIR -N ${COLD_POOL}2
cold_mount ${COLD_POOL}2/fs $COLD_DIR/mnt2
log_must test "$(xxh128digest $COLD_DIR/mnt2/b)" = "$sumb"
log_must zfs rewrite -P -T normal $COLD_DIR/mnt2/b
log_must zfs rewrite -P -T cold $COLD_DIR/mnt2/b
log_must zpool scrub -w ${COLD_POOL}2
log_must check_pool_status ${COLD_POOL}2 "errors" "No known data errors"
log_must zpool export ${COLD_POOL}2
log_must zdb -bcc -e -p $COLD_DIR ${COLD_POOL}2
log_must zpool import -d $COLD_DIR $COLD_POOL
cold_check a $sum
cold_check b $sumb

log_pass "A cold vdev can be a mirror, and split"
