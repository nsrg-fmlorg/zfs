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
#	A replica has every write that an fsync() covered, and either side can
#	be the primary.
#
# STRATEGY:
#	1. Write to a volume, and replicate it to another pool meanwhile.
#	2. Cut the connection.  No fsync() may complete any more.
#	3. Promote the replica without force, and verify it.
#	4. Demote the old primary, whose fsync() has to fail now, and replicate
#	   in the other direction.
#	5. Change sides as planned, and compare the two.
#

verify_runnable "global"

function fsyncs
{
	typeset -i t n=0

	for t in 0 1 2 3 4 5 6 7; do
		(( n += $(od -An -tu8 -j $((t * 4096 + 16)) -N 8 $SR_LEDGER) ))
	done
	echo $n
}

log_assert "A replica has every write that an fsync() covered"
log_onexit syncrepl_cleanup

syncrepl_setup -b 4k
syncrepl_start_writer $SR_A
log_must zfs syncrepl enable $SR_A
syncrepl_connect $SR_A $SR_B
log_must syncrepl_has_state $SR_B promotable
for i in 1 2 3; do
	log_must zfs snapshot $SR_A@$i
	log_must zpool sync $TESTPOOL
done

syncrepl_disconnect
log_must wait_for 10 syncrepl_has_state $SR_A blocked
sleep 1
typeset before=$(fsyncs)
sleep 2
log_must test $before -gt 0
log_must test $before -eq $(fsyncs)

log_must zfs syncrepl promote $SR_B
syncrepl_verify $SR_B

log_mustnot zfs syncrepl demote $SR_A
log_must zfs syncrepl demote -f $SR_A
log_mustnot wait $SR_WRITER
SR_WRITER=
syncrepl_connect $SR_B $SR_A

syncrepl_start_writer $SR_B
sleep 3
syncrepl_stop_writer
log_must zfs syncrepl demote $SR_B
log_must wait $SR_CONNECT
SR_CONNECT=
log_must zfs syncrepl promote $SR_A
syncrepl_verify $SR_A
syncrepl_same_content

log_must zpool scrub -w $TESTPOOL
log_must zpool scrub -w $TESTPOOL2
log_must check_pool_status $TESTPOOL errors "No known data errors"
log_must check_pool_status $TESTPOOL2 errors "No known data errors"

log_pass "A replica has every write that an fsync() covered"
