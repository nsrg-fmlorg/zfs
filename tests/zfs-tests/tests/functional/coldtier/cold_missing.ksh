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
#	A pool works without its cold vdev, but for the data that is there.
#
# STRATEGY:
#	1. Take the vdev away while the pool is exported.  The pool must
#	   import, read other data, and take writes.
#	2. Reads of cold data must fail and not hang, and must not be taken
#	   for damage.  Cold files can be deleted.
#	3. Nothing moves to a vdev that isn't there.
#	4. Bring it back.  The data must be there again, without a trace.
#	5. The same while the pool is in use.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

# Not where the import looks for vdevs
COLD_AWAY=$TEST_BASE_DIR/coldtier.away

function cleanup
{
	log_must zinject -c all
	[[ -e $COLD_AWAY ]] && mv $COLD_AWAY $COLD_DIR/cold
	poolexists $COLD_POOL && zpool clear $COLD_POOL
	cold_cleanup
}

log_assert "A pool works without its cold vdev"
log_onexit cleanup

typeset -i M=$((1024 * 1024))

cold_setup
cold_file a
cold_file b
cold_file gone
typeset suma=$(xxh128digest $COLD_MNT/a) sumb=$(xxh128digest $COLD_MNT/b)
cold_file part
log_must cp $COLD_MNT/part $COLD_DIR/part
log_must dd if=/dev/urandom of=$COLD_DIR/new bs=1M count=1
log_must zfs rewrite -P -T cold $COLD_MNT/a $COLD_MNT/gone $COLD_MNT/part
cold_settle

log_must zpool export $COLD_POOL
log_must mv $COLD_DIR/cold $COLD_AWAY
log_must zpool import -d $COLD_DIR $COLD_POOL
log_must zpool status -v $COLD_POOL
typeset -A sums
log_must test "$(get_pool_prop health $COLD_POOL)" = DEGRADED

function without_cold
{
	cold_check b $sumb
	# An error, not a hang, and not a byte of something else
	timeout 60 dd if=$COLD_MNT/a of=$COLD_DIR/out bs=1M 2>$COLD_DIR/err
	log_must test $? -eq 1
	log_must grep -q "No such device or address" $COLD_DIR/err
	log_must test ! -s $COLD_DIR/out
	cold_file $1
	sums[$1]=$(xxh128digest $COLD_MNT/$1)
	# Part of a record can't be written without the rest of it.
	log_mustnot dd if=/dev/zero of=$COLD_MNT/a bs=4k count=1 seek=1 \
	    conv=notrunc
	# A whole one can.
	log_must dd if=$COLD_DIR/new of=$COLD_MNT/part bs=128k count=1 \
	    skip=$2 seek=$2 conv=notrunc
	log_must dd if=$COLD_DIR/new of=$COLD_DIR/part bs=128k count=1 \
	    skip=$2 seek=$2 conv=notrunc
	sync_pool $COLD_POOL
	log_must test "$(get_pool_prop health $COLD_POOL)" = DEGRADED
	log_must eval "zpool status -v $COLD_POOL | grep 'No known data errors'"
}

function returned # files written without the cold vdev
{
	cold_drop_cache
	cold_check a $suma
	cold_check b $sumb
	log_must cmp $COLD_MNT/part $COLD_DIR/part
	for f in "$@"; do
		cold_check $f ${sums[$f]}
	done
}

without_cold c 3
log_must rm $COLD_MNT/gone
cold_settle
# With the class gone, the command gives up in the end; don't wait for that.
timeout 5 zfs rewrite -P -T cold $COLD_MNT/b && log_fail "moved to nowhere"
cold_check b $sumb

log_must zpool export $COLD_POOL
log_must mv $COLD_AWAY $COLD_DIR/cold
log_must zpool import -d $COLD_DIR $COLD_POOL
log_must test "$(get_pool_prop health $COLD_POOL)" = ONLINE
# What was freed meanwhile is free, and what was written is there.
cold_between $(cold_alloc) $((31 * M)) $((33 * M))
returned c
log_must zfs rewrite -P -T cold $COLD_MNT/b
cold_drop_cache
cold_check b $sumb

# Now under way, and with nothing of the files in the ARC.
log_must zpool export $COLD_POOL
log_must zpool import -d $COLD_DIR $COLD_POOL
log_must zfs rewrite -P -T normal $COLD_MNT/b
cold_settle
cold_file gone2
log_must zfs rewrite -P -T cold $COLD_MNT/gone2
cold_settle
log_must zinject -d $COLD_DIR/cold -e io -T probe $COLD_POOL
log_must zinject -d $COLD_DIR/cold -e io -T write $COLD_POOL
timeout 5 zfs rewrite -P -T cold $COLD_MNT/b
log_must wait_vdev_state $COLD_POOL $COLD_DIR/cold FAULTED 30
log_must zinject -c all
cold_drop_cache
without_cold d 5
log_must rm $COLD_MNT/gone2
cold_settle
log_must zpool clear $COLD_POOL
log_must wait_vdev_state $COLD_POOL $COLD_DIR/cold ONLINE 30
cold_between $(cold_alloc) $((31 * M)) $((33 * M))
returned c d
log_must zpool scrub -w $COLD_POOL
log_must check_pool_status $COLD_POOL "errors" "No known data errors"

log_must zpool export $COLD_POOL
log_must zdb -bcc -e -p $COLD_DIR $COLD_POOL

log_pass "A pool works without its cold vdev"
