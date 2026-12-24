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
#	A crash during a move leaves every block in one place or the other.
#
# STRATEGY:
#	1. Freeze the pool, so that nothing that follows is ever committed.
#	2. Move files out and back, and import the pool as after a crash.
#	3. All data must read the same, and no space may be lost.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

log_assert "A crash during a move does no harm"
log_onexit cold_cleanup

cold_setup
cold_file a
cold_file b
typeset suma=$(xxh128digest $COLD_MNT/a) sumb=$(xxh128digest $COLD_MNT/b)
log_must zfs rewrite -P -T cold $COLD_MNT/b
cold_settle
typeset before=$(cold_alloc)

log_must zpool freeze $COLD_POOL
log_must zfs rewrite -P -T cold $COLD_MNT/a
log_must zfs rewrite -P -T normal $COLD_MNT/b
log_must zpool export $COLD_POOL
log_must zdb -bcc -e -p $COLD_DIR $COLD_POOL
log_must zpool import -d $COLD_DIR $COLD_POOL
cold_check a $suma
cold_check b $sumb
log_must test "$(cold_alloc)" = "$before"
log_must zpool scrub -w $COLD_POOL
log_must check_pool_status $COLD_POOL "errors" "No known data errors"

log_pass "A crash during a move does no harm"
