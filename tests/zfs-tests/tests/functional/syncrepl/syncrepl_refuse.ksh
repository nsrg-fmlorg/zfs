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
# http://www.illumos.org/license/CDDL.
#

#
# Copyright (c) 2026 Showta Ishizaki <zakinko@snowrabbit.org>
#

. $STF_SUITE/tests/functional/syncrepl/syncrepl.kshlib

#
# DESCRIPTION:
#	What could lose writes, or make both sides a primary, is refused.
#
# STRATEGY:
#	1. Try to change a primary and a secondary behind the back of the other.
#	2. Give a secondary frames that no primary sends.
#	3. Promote it with force, and see that the two don't connect again.
#

verify_runnable "global"

function refuses_to_connect # primary secondary
{
	log_mustnot zfs syncrepl connect -e "zfs syncrepl serve $2" $1
}

log_assert "Replication refuses what could lose writes"
log_onexit syncrepl_cleanup

syncrepl_setup
log_mustnot zfs syncrepl status $SR_A
log_mustnot zfs syncrepl enable $TESTPOOL
log_must zfs snapshot $SR_A@base
log_must eval "zfs send $SR_A@base | zfs receive $TESTPOOL/copy"
log_must zfs snapshot $TESTPOOL/copy@new
log_must zfs syncrepl enable -p continue $SR_A
log_mustnot eval "zfs send -i @base $TESTPOOL/copy@new | zfs receive $SR_A"
syncrepl_connect $SR_A $SR_B

log_mustnot zfs syncrepl enable $SR_B
log_mustnot zfs syncrepl promote $SR_A
log_mustnot zfs syncrepl promote $SR_B
log_mustnot zfs set volsize=128M $SR_A
log_mustnot zfs set volsize=128M $SR_B
log_mustnot zfs rollback $SR_A@base
log_mustnot zfs destroy -r $SR_A
log_mustnot eval "zfs send $SR_A@base | zfs receive -F $SR_A"

syncrepl_disconnect
log_must wait_for 10 syncrepl_has_state $SR_A alone
block_device_wait $ZVOL_DEVDIR/$SR_B
log_mustnot dd if=/dev/zero of=$ZVOL_DEVDIR/$SR_B bs=4k count=1 conv=notrunc
log_mustnot zfs syncrepl promote $SR_B
log_must syncrepl_frame $SR_B 100

log_must zfs syncrepl promote -f $SR_B
refuses_to_connect $SR_A $SR_B
refuses_to_connect $SR_B $SR_A

# Both were a primary at the same time: one has to give up its writes.
log_must zfs syncrepl demote -f $SR_A
refuses_to_connect $SR_A $SR_B
syncrepl_connect $SR_B $SR_A
syncrepl_disconnect

log_must wait_for 10 syncrepl_has_state $SR_B alone
log_must zfs syncrepl disable $SR_B
log_mustnot zfs syncrepl disable $SR_A
log_must zfs syncrepl disable -f $SR_A
log_must test "$(get_pool_prop feature@syncrepl $TESTPOOL)" = enabled

log_pass "Replication refuses what could lose writes"
