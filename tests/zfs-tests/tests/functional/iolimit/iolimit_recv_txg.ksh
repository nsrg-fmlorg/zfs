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
#	A receive into a limited dataset doesn't stop the rest of the pool.
#

verify_runnable "global"

typeset src=$TESTPOOL/$TESTFS/src
typeset dst=$TESTPOOL/$TESTFS/dst

function cleanup
{
	log_must zfs set iolimit_bw_write=none $dst
	wait
	datasetexists $src && destroy_dataset $src -r
	datasetexists $dst && destroy_dataset $dst -r
}

log_assert "A limited receive leaves the rest of the pool alone"

iolimit_reset
log_must create_dataset $src
log_must create_dataset $dst
log_onexit cleanup
log_must dd if=/dev/urandom of=$TESTDIR/src/file bs=1M count=32
log_must create_snapshot $src snap
log_must zfs set iolimit_bw_write=512K $dst

(zfs send $src@snap | zfs receive -u $dst/new) &
typeset pid=$!
log_must sleep 3

for i in 1 2 3 4 5; do
	stopwatch_start
	log_must dd if=/dev/zero of=$TESTDIR/file.txg bs=1M count=4
	log_must zpool sync $TESTPOOL
	typeset -i took=$(stopwatch_stop)
	log_note "write and sync took ${took}s"
	log_must test $took -le 3
done
log_must kill -0 $pid

log_must zfs set iolimit_bw_write=none $dst
wait $pid || log_fail "the released receive failed"
typeset mnt=$(get_prop mountpoint $dst/new)
log_must zfs mount $dst/new
log_must cmp $TESTDIR/src/file $mnt/file
rm -f $TESTDIR/file.txg

log_pass "A limited receive leaves the rest of the pool alone"
