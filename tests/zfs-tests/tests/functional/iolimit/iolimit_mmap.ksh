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
#	Data written through a mapping is charged when written back, and none
#	of it is lost when the process is killed while waiting for the limit.
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS/mmap
typeset dir=$TESTDIR/mmap

function cleanup
{
	datasetexists $fs && destroy_dataset $fs
}

function mmap_fill # file megabytes
{
	exec python3 -c '
import mmap, sys
size = int(sys.argv[2]) << 20
f = open(sys.argv[1], "r+b")
f.truncate(size)
m = mmap.mmap(f.fileno(), size)
for i in range(0, size, 4096):
    m[i:i + 4096] = (b"%015d\n" % i) * 256
open(sys.argv[1] + ".ready", "w").close()
m.flush()
' $1 $2
}

function mmap_verify # file megabytes
{
	python3 -c '
import sys
size = int(sys.argv[2]) << 20
f = open(sys.argv[1], "rb")
for i in range(0, size, 4096):
    if f.read(4096) != (b"%015d\n" % i) * 256:
        sys.exit("bad data at %d" % i)
' $1 $2
}

log_assert "Memory mapped writes are limited and never lost"
log_onexit cleanup

iolimit_reset
log_must create_dataset $fs
log_must zfs set sync=standard $fs

log_must touch $dir/a
log_must zfs set iolimit_bw_write=4M $fs
stopwatch_start
log_must eval "(mmap_fill $dir/a 16)"
typeset -i took=$(stopwatch_stop)
log_note "16M written in ${took}s at 4M/s"
log_must test $took -ge 3
log_must test $took -le 6
log_must mmap_verify $dir/a 16

log_must touch $dir/b
log_must zfs set iolimit_bw_write=512K $fs
mmap_fill $dir/b 16 &
typeset pid=$!
while [[ ! -e $dir/b.ready ]]; do
	log_must kill -0 $pid
	sleep 0.1
done
log_must sleep 2
log_must kill -9 $pid
wait $pid
log_must zfs set iolimit_bw_write=none $fs

log_must_busy zpool export $TESTPOOL
log_must zpool import $TESTPOOL
log_must mmap_verify $dir/a 16
log_must mmap_verify $dir/b 16

# Reading through a mapping is charged as well.
log_must zfs set iolimit_bw_read=4M $fs
stopwatch_start
log_must python3 -c '
import mmap, sys
f = open(sys.argv[1], "rb")
m = mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ)
sum(m[i] for i in range(0, len(m), 4096))
' $dir/b
took=$(stopwatch_stop)
log_note "16M read in ${took}s at 4M/s"
log_must test $took -ge 3
log_must test $took -le 6

log_pass "Memory mapped writes are limited and never lost"
