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
#	With iolimit_charge=physical, reading what is cached is free, what has
#	to be read from the disks is charged, and writes are charged for what
#	is left of them after compression.
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS/physical
typeset dir=$TESTDIR/physical

function cleanup
{
	datasetexists $fs && destroy_dataset $fs
}

function timed # min max command...
{
	typeset -r min=$1 max=$2
	shift 2

	stopwatch_start
	log_must "$@"
	typeset -i took=$(stopwatch_stop)
	log_note "took ${took}s, expected $min to $max"
	log_must test $took -ge $min
	log_must test $took -le $max
}

function compressible # file megabytes
{
	python3 -c '
import sys
for i in range(int(sys.argv[2]) * 256):
    sys.stdout.buffer.write((b"%015d\n" % i) * 256)
' x $2 | dd of=$1 bs=128K iflag=fullblock status=none
}

function drop_cache
{
	log_must_busy zpool export $TESTPOOL
	log_must zpool import $TESTPOOL
}

log_assert "Physical limits charge what goes to the disks"
log_onexit cleanup

iolimit_reset
log_must create_dataset $fs
log_must zfs set recordsize=128K $fs
log_must zfs set compression=lz4 $fs
log_must zfs set primarycache=all $fs
log_must dd if=/dev/urandom of=$dir/file bs=1M count=16

# Cached reads are free, others are not.
log_must zfs set iolimit_bw_read=4M $fs
timed 3 5 dd if=$dir/file of=/dev/null bs=1M
log_must zfs set iolimit_charge=physical $fs
timed 0 1 dd if=$dir/file of=/dev/null bs=1M
drop_cache
timed 3 6 dd if=$dir/file of=/dev/null bs=1M
timed 0 1 dd if=$dir/file of=/dev/null bs=1M
if is_linux; then
	log_must zfs set direct=standard $fs
	drop_cache
	timed 3 6 dd if=$dir/file of=/dev/null bs=1M iflag=direct
fi

# Somebody reading from the disks doesn't slow down those who don't.
log_must dd if=/dev/urandom of=$dir/cached bs=1M count=16
log_must dd if=/dev/urandom of=$dir/other bs=1M count=64
drop_cache
log_must dd if=$dir/cached of=/dev/null bs=1M
dd if=$dir/other of=/dev/null bs=1M &
typeset pid=$!
log_must sleep 2
timed 0 1 dd if=$dir/cached of=/dev/null bs=1M
log_must kill -0 $pid
log_must zfs set iolimit_bw_read=none $fs
wait $pid

# 16M in 128K blocks is 128 operations, plus a bit of metadata.
drop_cache
log_must zfs set iolimit_op_read=32 $fs
timed 3 7 dd if=$dir/file of=/dev/null bs=1M
log_must zfs set iolimit_op_read=none $fs

# Writes are charged at the ratio they compress at.
log_must zfs set iolimit_bw_write=4M $fs
timed 5 12 dd if=/dev/urandom of=$dir/random bs=1M count=32
log_must compressible $dir/warmup 2
sync_pool $TESTPOOL
log_must compressible $dir/warmup 8
sync_pool $TESTPOOL
timed 0 8 compressible $dir/compressible 64
log_must zfs set iolimit_charge=logical $fs
timed 14 19 compressible $dir/compressible 64
log_must zfs set iolimit_bw_write=none $fs

# A limit of the parent goes on charging in its own way.
log_must zfs set iolimit_bw_read=4M $TESTPOOL/$TESTFS
log_must zfs set iolimit_charge=physical $fs
log_must zfs set iolimit_bw_read=100M $fs
timed 3 5 dd if=$dir/file of=/dev/null bs=1M
log_must zfs set iolimit_bw_read=none $TESTPOOL/$TESTFS

log_mustnot zfs set iolimit_charge=bogus $fs
log_mustnot zfs set iolimit_charge=2 $fs

log_pass "Physical limits charge what goes to the disks"
