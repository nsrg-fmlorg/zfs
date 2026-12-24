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
#	With an age, only data that was neither read nor written since moves.
#
# STRATEGY:
#	1. Write a file, wait, write another.  Only the first is old enough.
#	2. Read the first.  It is warm, and comes back.
#	3. What just came back does not leave again at once.
#	4. Without atime, nobody knows, and the command refuses.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

function cleanup
{
	cold_cleanup
	log_must restore_tunable SPA_NOTE_TXG_TIME
}

log_assert "The age decides what moves to the cold class"
log_onexit cleanup

typeset -i M=$((1024 * 1024))

log_must save_tunable SPA_NOTE_TXG_TIME
log_must set_tunable64 SPA_NOTE_TXG_TIME 1

cold_setup -O relatime=off
cold_file old
for i in 1 2 3 4 5 6 7 8 9 10; do
	sleep 2
	log_must touch $COLD_MNT/tick
	sync_pool $COLD_POOL
done
cold_file new

log_must zfs rewrite -P -T cold -a 1h -r $COLD_MNT
cold_between $(cold_alloc) 0 $M
log_must zfs rewrite -P -T cold -a 10s -r $COLD_MNT
cold_between $(cold_alloc) $((16 * M)) $((17 * M))

# Not read since: it stays.  Read: it returns.
log_must zfs rewrite -P -T normal -a 10s -r $COLD_MNT
cold_between $(cold_alloc) $((16 * M)) $((17 * M))
log_must dd if=$COLD_MNT/old of=/dev/null bs=1M
log_must zfs rewrite -P -T normal -a 10s -r $COLD_MNT
cold_settle
cold_between $(cold_alloc) 0 $M

# A forged access time is not enough, the blocks have just moved.
log_must touch -a -d "2001-01-01 00:00:00" $COLD_MNT/old
log_must zfs rewrite -P -T cold -a 10s $COLD_MNT/old
cold_between $(cold_alloc) 0 $M

log_must zfs set atime=off $COLD_FS
log_mustnot zfs rewrite -P -T cold -a 10s $COLD_MNT/old
log_must zfs rewrite -P -T cold $COLD_MNT/old
cold_between $(cold_alloc) $((16 * M)) $((17 * M))

log_pass "The age decides what moves to the cold class"
