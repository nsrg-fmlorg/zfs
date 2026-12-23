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
#	Limits don't cost any data: files written under a limit survive an
#	export and a crash, replaying the log is not slowed down by the limit,
#	and scrub, snapshots and send go on.
#

verify_runnable "global"

typeset pool=$TESTPOOL.iol
typeset vdev=$TEST_BASE_DIR/iolimit.vdev
typeset copy=$TEST_BASE_DIR/iolimit.copy

function cleanup
{
	poolexists $pool && destroy_pool $pool
	rm -rf $vdev $copy
}

log_assert "No data is lost under a limit"
log_onexit cleanup

log_must truncate -s 512M $vdev
log_must zpool create -O recordsize=128K $pool $vdev
log_must zfs create $pool/fs
log_must mkdir -p $copy
log_must dd if=/dev/urandom of=$copy/file bs=1M count=16
log_must dd if=/dev/zero of=/$pool/fs/sync conv=fdatasync,fsync bs=1 count=1

# Leave everything from here on to the intent log.
log_must zfs set iolimit_bw_write=2M $pool/fs
log_must zfs set iolimit_op_write=1000 $pool/fs
log_must zpool sync $pool
log_must zpool freeze $pool
log_must dd if=$copy/file of=/$pool/fs/file bs=128K oflag=sync
for i in {1..200}; do
	echo $i | dd of=/$pool/fs/small.$i oflag=sync status=none ||
	    log_fail "small.$i"
done
log_must rm /$pool/fs/small.{1..100}
log_must dd if=/dev/zero of=/$pool/fs/last conv=fdatasync,fsync bs=1 count=1

log_must zfs unmount /$pool/fs
log_must zpool export $pool
stopwatch_start
log_must zpool import -f -d $TEST_BASE_DIR $pool
typeset -i took=$(stopwatch_stop)
log_note "replay took ${took}s"
log_must test $took -le 5
log_must cmp $copy/file /$pool/fs/file
for i in {101..200}; do
	[[ $(cat /$pool/fs/small.$i) == $i ]] || log_fail "small.$i"
done
log_mustnot test -e /$pool/fs/small.1

log_must zfs set iolimit_bw_total=4M $pool/fs
dd if=$copy/file of=/$pool/fs/file2 bs=1M &
typeset pid=$!
log_must zfs snapshot $pool/fs@a
log_must zpool scrub -w $pool
log_must zfs snapshot $pool/fs@b
wait $pid || log_fail "the limited write failed"
log_must zfs snapshot $pool/fs@c
log_must eval "zfs send -R $pool/fs@c | zfs receive -x iolimit_bw_total \
    -x iolimit_bw_write -x iolimit_op_write $pool/new"
log_must zpool export $pool
log_must zpool import -d $TEST_BASE_DIR $pool
log_must zfs set iolimit_bw_total=none $pool/fs
for f in fs/file fs/file2 new/file new/file2; do
	log_must cmp $copy/file /$pool/$f
done
log_must zpool scrub -w $pool
log_must check_pool_status $pool errors "No known data errors"
log_must zdb -bcc $pool

log_pass "No data is lost under a limit"
