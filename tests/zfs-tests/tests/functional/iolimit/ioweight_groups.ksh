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
#	ioweight can be set, received, inherited, renamed and removed under
#	load, on more datasets than there are groups, without harm to the data.
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS/weight
typeset -i i
typeset pid=""

function cleanup
{
	[[ -n $pid ]] && kill $pid && wait $pid
	datasetexists $fs && destroy_dataset $fs -R
	datasetexists $fs.recv && destroy_dataset $fs.recv -R
	rm -f $TEST_BASE_DIR/weight.stream
}

log_assert "Weights can be changed at any time"
log_onexit cleanup

log_must create_dataset $fs
log_must zfs create $fs/a
log_must zfs create $fs/a/child
log_must zfs create $fs/b

log_must test "$(zfs get -H -o value ioweight $fs/a)" = "100"
for bad in 0 1001 -1 none bogus 18446744073709551615; do
	log_mustnot zfs set ioweight=$bad $fs/a
done
log_must zfs set ioweight=1 $fs/a
log_must zfs set ioweight=1000 $fs/a
log_must test "$(zfs get -H -o value ioweight $fs/a/child)" = "1000"

typeset mnt=$(get_prop mountpoint $fs)
fio --name=load --directory=$mnt/a/child --rw=randrw --bs=8k --size=16M \
    --numjobs=8 --thread --fsync=16 --time_based --runtime=600 \
    --fallocate=none --output=/dev/null &
pid=$!

for ((i = 0; i < 20; i++)); do
	log_must zfs set ioweight=$((RANDOM % 1000 + 1)) $fs/a
	log_must zfs set ioweight=$((RANDOM % 1000 + 1)) $fs/a/child
	log_must zfs inherit ioweight $fs/a/child
	log_must zfs rename -u $fs/b $fs/c
	log_must zfs rename -u $fs/c $fs/b
	log_must zfs snapshot $fs/a/child@$i
	log_must zfs inherit ioweight $fs/a
done

# One more than there are groups for.
for ((i = 0; i < 70; i++)); do
	log_must zfs create -o ioweight=$((i + 1)) $fs/b/$i
	echo $i > $mnt/b/$i/file || log_fail "write to $i"
done
log_must zpool sync $TESTPOOL
for ((i = 0; i < 70; i++)); do
	[[ $(cat $mnt/b/$i/file) == $i ]] || log_fail "read from $i"
done
log_must zfs destroy -r $fs/b
log_must kill -0 $pid
kill $pid
wait $pid
pid=""

log_must zfs set ioweight=300 $fs/a
log_must dd if=/dev/urandom of=$mnt/a/file bs=1M count=16
log_must zfs snapshot $fs/a@send
log_must eval "zfs send -p $fs/a@send > $TEST_BASE_DIR/weight.stream"
log_must eval "zfs receive $fs.recv < $TEST_BASE_DIR/weight.stream"
log_must test "$(zfs get -H -o value ioweight $fs.recv)" = "300"
log_must test "$(zfs get -H -o source ioweight $fs.recv)" = "received"
log_must_busy zpool export $TESTPOOL
log_must zpool import $TESTPOOL
log_must cmp $mnt/a/file $(get_prop mountpoint $fs.recv)/file
log_must zpool scrub -w $TESTPOOL
log_must check_pool_status $TESTPOOL errors "No known data errors"

log_pass "Weights can be changed at any time"
