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
#	zfs send and zfs receive are limited by default, and are not by the
#	limits of a dataset with iolimit_sendrecv=off, which keep limiting
#	everything else.
#

verify_runnable "global"

typeset src=$TESTPOOL/$TESTFS/src
typeset dst=$TESTPOOL/$TESTFS/dst
typeset stream=$TEST_BASE_DIR/iolimit_sendrecv.$$

function cleanup
{
	datasetexists $src && destroy_dataset $src -r
	datasetexists $dst && destroy_dataset $dst -r
	rm -f $stream
}

function timed # min max command
{
	stopwatch_start
	log_must eval "$3"
	typeset -i took=$(stopwatch_stop)
	log_note "took ${took}s, expected $1 to $2: $3"
	log_must test $took -ge $1
	log_must test $took -le $2
}

function receive # min max
{
	timed $1 $2 "zfs receive $dst/new <$stream"
	log_must cmp $TESTDIR/src/file $TESTDIR/dst/new/file
	log_must destroy_dataset $dst/new -r
}

log_assert "iolimit_sendrecv decides if limits apply to send and receive"
log_onexit cleanup

iolimit_reset
log_must create_dataset $src
log_must create_dataset $dst
log_must dd if=/dev/urandom of=$TESTDIR/src/file bs=1M count=16
log_must zfs snapshot $src@snap
log_must eval "zfs send $src@snap >$stream"

for ds in $src $dst; do
	log_must test "$(get_prop iolimit_sendrecv $ds)" == on
done

# Send
log_must zfs set iolimit_bw_read=4M $src
timed 3 6 "zfs send $src@snap >/dev/null"
log_must zfs set iolimit_sendrecv=off $src
timed 0 1 "zfs send $src@snap >/dev/null"
timed 3 6 "dd if=$TESTDIR/src/file of=/dev/null bs=1M"

# What has to be read from the disks isn't charged, either.
log_must zfs set iolimit_charge=physical $src
log_must_busy zpool export $TESTPOOL
log_must zpool import $TESTPOOL
timed 0 1 "zfs send $src@snap >/dev/null"
log_must zfs set iolimit_sendrecv=on $src
log_must_busy zpool export $TESTPOOL
log_must zpool import $TESTPOOL
timed 3 7 "zfs send $src@snap >/dev/null"
log_must zfs set iolimit_charge=logical $src

# Every dataset decides for its own limits.
log_must zfs set iolimit_sendrecv=off $src
log_must zfs set iolimit_bw_read=4M $TESTPOOL/$TESTFS
timed 3 6 "zfs send $src@snap >/dev/null"
log_must zfs set iolimit_sendrecv=off $TESTPOOL/$TESTFS
timed 0 1 "zfs send $src@snap >/dev/null"
log_must zfs set iolimit_bw_read=none $TESTPOOL/$TESTFS
log_must zfs set iolimit_sendrecv=on $TESTPOOL/$TESTFS
log_must zfs set iolimit_bw_read=none $src

# Receive
log_must zfs set iolimit_bw_write=4M $dst
receive 3 6
log_must zfs set iolimit_sendrecv=off $dst
receive 0 2
timed 3 6 "dd if=$TESTDIR/src/file of=$TESTDIR/dst/file bs=1M"
log_must zfs set iolimit_sendrecv=on $dst
receive 3 6

# The setting survives an import, and turning it off lets a receive go.
log_must zfs set iolimit_sendrecv=off $dst
log_must_busy zpool export $TESTPOOL
log_must zpool import $TESTPOOL
receive 0 2
log_must zfs set iolimit_sendrecv=on $dst
log_must zfs set iolimit_bw_write=128K $dst
zfs receive $dst/new <$stream &
typeset pid=$!
log_must sleep 3
log_must kill -0 $pid
stopwatch_start
log_must zfs set iolimit_sendrecv=off $dst
log_must wait $pid
log_must test $(stopwatch_stop) -le 5
log_must cmp $TESTDIR/src/file $TESTDIR/dst/new/file

log_mustnot zfs set iolimit_sendrecv=maybe $dst

log_pass "iolimit_sendrecv decides if limits apply to send and receive"
