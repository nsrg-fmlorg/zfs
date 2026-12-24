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
#	A cold vdev that fails writes costs neither data nor the pool.
#
# STRATEGY:
#	1. Let writes to the cold vdev fail during a move.  The data must stay
#	   in the normal class, and the pool must not suspend.
#	2. The class rests, then takes data again.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

function cleanup
{
	log_must zinject -c all
	cold_cleanup
	log_must restore_tunable COLD_RETRY_SECS
}

log_assert "Failed writes to the cold class do no harm"
log_onexit cleanup

typeset -i M=$((1024 * 1024))

log_must save_tunable COLD_RETRY_SECS
log_must set_tunable64 COLD_RETRY_SECS 5

cold_setup
cold_file a 64
typeset sum=$(xxh128digest $COLD_MNT/a)
log_must zinject -d $COLD_DIR/cold -e io -T write $COLD_POOL
log_must zfs rewrite -P -T cold -l 16m $COLD_MNT/a
sync_pool $COLD_POOL
cold_between $(cold_alloc) 0 $M
log_must test "$(get_pool_prop health $COLD_POOL)" != SUSPENDED
cold_drop_cache
cold_check a $sum

# The class rests now, and the command waits for it.
log_must zinject -c all
log_must zpool clear $COLD_POOL
log_must wait_vdev_state $COLD_POOL $COLD_DIR/cold ONLINE 30
log_must zfs rewrite -P -T cold $COLD_MNT/a
cold_between $(cold_alloc) $((64 * M)) $((65 * M))
cold_drop_cache
cold_check a $sum

log_must zpool export $COLD_POOL
log_must zdb -bcc -e -p $COLD_DIR $COLD_POOL

log_pass "Failed writes to the cold class do no harm"
