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
#	A volume with a full queue of requests waiting for its limit doesn't
#	take the threads that other volumes need, and gets its own data right.
#

verify_runnable "global"

typeset slow=$TESTPOOL/$TESTFS/slow
typeset fast=$TESTPOOL/$TESTFS/fast

function cleanup
{
	datasetexists $slow && log_must zfs set iolimit_bw_write=none $slow
	wait
	datasetexists $slow && log_must_busy zfs destroy $slow
	datasetexists $fast && log_must_busy zfs destroy $fast
	rm -f $TESTDIR/pattern
}

log_assert "A limited volume leaves other volumes alone"
log_onexit cleanup

iolimit_reset
log_must zfs create -V 256M $slow
log_must zfs create -V 256M $fast
block_device_wait $ZVOL_DEVDIR/$slow $ZVOL_DEVDIR/$fast
log_must dd if=/dev/urandom of=$TESTDIR/pattern bs=1M count=128

log_must zfs set iolimit_bw_write=1M $slow
for i in {0..127}; do
	dd if=$TESTDIR/pattern of=$ZVOL_DEVDIR/$slow bs=1M count=1 \
	    skip=$i seek=$i conv=notrunc oflag=direct status=none &
done
log_must sleep 2

stopwatch_start
log_must dd if=$TESTDIR/pattern of=$ZVOL_DEVDIR/$fast bs=1M count=64 \
    conv=notrunc oflag=direct
typeset -i took=$(stopwatch_stop)
log_note "64M written to the unlimited volume in ${took}s"
log_must test $took -le 10

# Raising the limit lets the rest through at once.
stopwatch_start
log_must zfs set iolimit_bw_write=none $slow
wait
took=$(stopwatch_stop)
log_must test $took -le 20
log_must cmp -n $((128 * 1048576)) $TESTDIR/pattern $ZVOL_DEVDIR/$slow

log_pass "A limited volume leaves other volumes alone"
