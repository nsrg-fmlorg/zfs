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
# Copyright (c) 2026, Showta Ishizaki <zakinko@snowrabbit.org>
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/iolimit/iolimit_common.kshlib

#
# DESCRIPTION:
#	Requests waiting for a limit go on when the limit is raised, go away
#	when the process is killed, and leave nothing for others to pay for.
#

verify_runnable "global"

function cleanup
{
	log_must zfs set iolimit_bw_write=none $TESTPOOL/$TESTFS
	log_must zfs set iolimit_op_read=none $TESTPOOL/$TESTFS
	rm -f $TESTDIR/release.*
}

function wait_gone # pid seconds
{
	typeset -i i

	for ((i = 0; i < $2 * 10; i++)); do
		kill -0 $1 2>/dev/null || return 0
		sleep 0.1
	done
	return 1
}

log_assert "Waiting for a limit ends when it is raised or on SIGKILL"
log_onexit cleanup

iolimit_reset

# Eight minutes worth of writes.
log_must zfs set iolimit_bw_write=128K $TESTPOOL/$TESTFS
dd if=/dev/zero of=$TESTDIR/release.0 bs=1M count=60 &
typeset pid=$!
log_must sleep 2
log_must kill -0 $pid
log_must zfs set iolimit_bw_write=none $TESTPOOL/$TESTFS
log_must wait_gone $pid 5
wait $pid || log_fail "the released write failed"
log_must test $(stat_size $TESTDIR/release.0) -eq $((60 * 1048576))

# A single request that would have to wait for more than two hours.
log_must zfs set iolimit_bw_write=8K $TESTPOOL/$TESTFS
dd if=/dev/zero of=$TESTDIR/release.1 bs=64M count=1 &
pid=$!
log_must sleep 2
log_must kill -0 $pid
log_must kill -9 $pid
log_must wait_gone $pid 5
wait $pid

# It never happened, so it must not be charged for.
stopwatch_start
log_must dd if=/dev/zero of=$TESTDIR/release.2 bs=8K count=2
log_must test $(stopwatch_stop) -le 4
log_must zfs set iolimit_bw_write=none $TESTPOOL/$TESTFS

# Limits below what a second is divided into are kept.
log_must zfs set iolimit_op_read=3 $TESTPOOL/$TESTFS
stopwatch_start
log_must fsop 12 stat $TESTDIR/release.2
log_must stopwatch_check 4

log_pass "Waiting for a limit ends when it is raised or on SIGKILL"
