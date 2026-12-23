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
#	A limit that came with a receive is enforced like any other, also
#	after the pool is exported and imported, and "zfs inherit -S" takes
#	effect at once.
#

verify_runnable "global"

typeset src=$TESTPOOL/$TESTFS/src
typeset dst=$TESTPOOL/$TESTFS/dst

function cleanup
{
	datasetexists $src && destroy_dataset $src -r
	datasetexists $dst && destroy_dataset $dst -r
}

function read_dst # expected seconds
{
	log_must iolimit_bw 1 6 $1 "$TESTDIR/dst/file" "/dev/null"
}

log_assert "Received limits are enforced"
log_onexit cleanup

iolimit_reset
log_must create_dataset $src
log_must dd if=/dev/urandom of=$TESTDIR/src/file bs=1M count=6
log_must zfs set iolimit_bw_read=2M $src
log_must create_snapshot $src snap
log_must eval "zfs send -p $src@snap | zfs receive $dst"
log_must zfs set iolimit_bw_read=none $src
log_must test "$(zfs get -H -o source iolimit_bw_read $dst)" = "received"

read_dst 3
log_must_busy zpool export $TESTPOOL
log_must zpool import $TESTPOOL
read_dst 3

log_must zfs set iolimit_bw_read=none $dst
read_dst 0
log_must zfs inherit -S iolimit_bw_read $dst
read_dst 3

log_must zfs set iolimit_bw_read=1M $dst
read_dst 6
log_must zfs inherit -S iolimit_bw_read $dst
read_dst 3

log_pass "Received limits are enforced"
