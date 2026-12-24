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
#	Data moves to the cold class and back, and frees its space there.
#
# STRATEGY:
#	1. Move a file out.  Its data must be on the cold vdev, and read the
#	   same.  Other data must not go there.
#	2. Export and import, scrub, and check with zdb.
#	3. Overwrite a part.  The new blocks belong to the normal class.
#	4. Move it back, and out again, and delete it.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

log_assert "Data can be moved to the cold class and back"
log_onexit cold_cleanup

typeset -i M=$((1024 * 1024))

cold_setup
log_must test "$(get_pool_prop feature@cold_class $COLD_POOL)" = active
cold_file a
cold_file b
typeset suma=$(xxh128digest $COLD_MNT/a) sumb=$(xxh128digest $COLD_MNT/b)
cold_between $(cold_alloc) 0 $M

log_must zfs rewrite -P -T cold $COLD_MNT/a
cold_between $(cold_alloc) $((16 * M)) $((17 * M))
cold_settle
typeset normal=$(cold_alloc $COLD_DIR/normal)
cold_between $normal $((16 * M)) $((22 * M))
cold_drop_cache
cold_check a $suma
cold_check b $sumb

# Once there, there is nothing to do, and nothing to read.
log_must zfs rewrite -P -T cold $COLD_MNT/a
cold_between $(cold_alloc) $((16 * M)) $((17 * M))

log_must zpool export $COLD_POOL
log_must zdb -bcc -e -p $COLD_DIR $COLD_POOL
log_must zpool import -d $COLD_DIR $COLD_POOL
cold_check a $suma
log_must zpool scrub -w $COLD_POOL
log_must check_pool_status $COLD_POOL "errors" "No known data errors"

log_must dd if=/dev/urandom of=$COLD_MNT/a bs=1M count=4 conv=notrunc
cold_settle
cold_between $(cold_alloc) $((12 * M)) $((13 * M))
suma=$(xxh128digest $COLD_MNT/a)

log_must zfs rewrite -P -T normal $COLD_MNT/a
cold_settle
cold_between $(cold_alloc) 0 $M
cold_drop_cache
cold_check a $suma

log_must zfs rewrite -P -T cold -r $COLD_MNT
cold_settle
cold_between $(cold_alloc) $((32 * M)) $((33 * M))
log_must rm $COLD_MNT/a $COLD_MNT/b
cold_settle
cold_between $(cold_alloc) 0 $M

log_must zpool export $COLD_POOL
log_must zdb -bcc -e -p $COLD_DIR $COLD_POOL

log_pass "Data can be moved to the cold class and back"
