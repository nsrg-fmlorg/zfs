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
#	Datasets that compete for a pool share it in proportion to their
#	ioweight, both when reading and when writing, and one that has the
#	pool for itself gets all of it, whatever its weight.
#

verify_runnable "global"

typeset pool=$TESTPOOL.iow
typeset vdev=$TEST_BASE_DIR/ioweight.vdev
typeset -i dirty_max=$(get_tunable DIRTY_DATA_MAX)

function cleanup
{
	set_tunable64 DIRTY_DATA_MAX $dirty_max
	zinject -c all >/dev/null
	poolexists $pool && destroy_pool $pool
	rm -f $vdev $TEST_BASE_DIR/ioweight.*.json
}

function kbytes # dataset read|write
{
	python3 -c '
import json, sys
j = json.load(open(sys.argv[1]))["jobs"][0][sys.argv[2]]
print(int(j["bw"]))
' $TEST_BASE_DIR/ioweight.$1.json $2
}

#
# Writing a block again in the same transaction group costs nothing, so write to
# more than what fits into one.
#
function run_fio # dataset read|write [option]
{
	typeset size=8M jobs=32

	[[ $2 == write ]] && size=40M && jobs=16
	fio --name=$1 --directory=/$pool/$1 --rw=rand$2 --bs=128k \
	    --size=$size --numjobs=$jobs --thread --group_reporting --time_based \
	    --runtime=20 --ramp_time=4 --ioengine=psync --fallocate=none \
	    --output-format=json --output=$TEST_BASE_DIR/ioweight.$1.json $3
}

# Run the same load on both and print a's bandwidth in percent of b's.
function compete # read|write
{
	run_fio a $1 &
	run_fio b $1 &
	wait
	typeset -i a=$(kbytes a $1) b=$(kbytes b $1)
	log_note "$1: a ${a}K/s, b ${b}K/s"
	log_must test $b -gt 0
	((ratio = a * 100 / b))
}

function expect # min max
{
	log_note "a got ${ratio}% of b, expected $1 to $2"
	log_must test $ratio -ge $1
	log_must test $ratio -le $2
}

log_assert "Datasets share the pool in proportion to their ioweight"
log_onexit cleanup

log_must truncate -s 3G $vdev
log_must zpool create -O recordsize=128K -O compression=off \
    -O atime=off $pool $vdev
for ds in a b; do
	log_must zfs create $pool/$ds
	# Leave the ARC out of it.
	log_must zfs set primarycache=metadata $pool/$ds
	log_must zfs set prefetch=none $pool/$ds
	log_must fio --name=$ds --directory=/$pool/$ds --rw=write --bs=1M \
	    --size=8M --numjobs=32 --thread --fallocate=none --output=/dev/null
done
log_must_busy zpool export $pool
log_must zpool import -d $TEST_BASE_DIR $pool

# A disk with some 400 IOPS.
log_must zinject -d $vdev -D 10:4 $pool

typeset -i ratio
compete read
expect 60 170

log_must zfs set ioweight=400 $pool/a
compete read
expect 250 550
log_must zfs set ioweight=100 $pool/b
compete read
expect 250 550
log_must zfs set ioweight=800 $pool/b
compete read
expect 30 80

# Alone, even the smallest weight gets everything.
log_must zfs set ioweight=1 $pool/a
run_fio b read
typeset -i alone=$(kbytes b read)
run_fio a read
typeset -i low=$(kbytes a read)
log_note "alone: weight 800 ${alone}K/s, weight 1 ${low}K/s"
log_must test $((low * 100 / alone)) -ge 70

log_must set_tunable64 DIRTY_DATA_MAX $((64 * 1048576))
log_must zfs set ioweight=100 $pool/a
log_must zfs set ioweight=100 $pool/b
compete write
expect 50 200
log_must zfs set ioweight=400 $pool/a
compete write
expect 200 1000
log_must zfs set ioweight=100 $pool/a
log_must zfs set ioweight=400 $pool/b
compete write
expect 10 50

# What somebody with a high weight doesn't use is there for the others.
run_fio a write
alone=$(kbytes a write)
run_fio b write --rate=64k &
run_fio a write
wait
low=$(kbytes a write)
log_note "write: alone ${alone}K/s, next to $(kbytes b write)K/s ${low}K/s"
log_must test $((low * 100 / alone)) -ge 70

log_pass "Datasets share the pool in proportion to their ioweight"
