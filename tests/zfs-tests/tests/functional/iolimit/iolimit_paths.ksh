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
#	The ways of doing I/O other than plain read(2) and write(2) are
#	charged, and charged once: direct I/O, cloning, copy_file_range(2),
#	and "zfs rewrite".
#

verify_runnable "global"

typeset fs=$TESTPOOL/$TESTFS/paths
typeset dir=$TESTDIR/paths
typeset copy=$TEST_BASE_DIR/iolimit_paths.$$

function cleanup
{
	datasetexists $fs && destroy_dataset $fs
	rm -f $copy
}

function timed # expected-seconds command...
{
	typeset -r exp=$1
	shift

	sync_pool $TESTPOOL
	stopwatch_start
	log_must "$@"
	stopwatch_check $exp || log_fail "$* was not charged as expected"
}

log_assert "All the ways of doing I/O are charged once"
log_onexit cleanup

iolimit_reset
log_must create_dataset $fs
log_must zfs set recordsize=128K $fs
log_must dd if=/dev/urandom of=$dir/file bs=1M count=16
sync_pool $TESTPOOL

log_must zfs set iolimit_bw_write=4M $fs
timed 4 zfs rewrite $dir/file
timed 4 dd if=$dir/file of=$dir/buffered bs=1M
if is_linux; then
	log_must zfs set direct=standard $fs
	timed 4 dd if=/dev/zero of=$dir/buffered bs=1M count=16 \
	    conv=notrunc oflag=direct
fi
timed 4 clonefile -f $dir/file $dir/clone 0 0 $((16 * 1048576))
log_must cmp $dir/file $dir/clone
if is_linux; then
	timed 4 clonefile -r $dir/file $dir/copied 0 0 $((16 * 1048576))
	log_must cmp $dir/file $dir/copied
fi
# A file system may have to give up and start over if memory isn't there.
log_must cp $dir/file $copy
timed 4 python3 -c '
import mmap, os, sys
src = open(sys.argv[1], "rb")
data = mmap.mmap(src.fileno(), 0, prot=mmap.PROT_READ)
dst = os.open(sys.argv[2], os.O_WRONLY | os.O_CREAT)
sys.exit(os.write(dst, data) != len(data))
' $copy $dir/mapped
log_must cmp $copy $dir/mapped
log_must zfs set iolimit_bw_write=none $fs

log_must zfs set iolimit_bw_read=4M $fs
timed 4 dd if=$dir/file of=/dev/null bs=1M
timed 4 dd if=$dir/file of=/dev/null bs=16M count=1
if is_linux; then
	timed 4 dd if=$dir/file of=/dev/null bs=1M iflag=direct
fi
timed 4 zfs rewrite $dir/file
log_must zfs set iolimit_bw_read=none $fs

# 16M in 128K blocks is 128 operations, whichever way they come.
log_must zfs set iolimit_op_read=32 $fs
timed 4 dd if=$dir/file of=/dev/null bs=1M
timed 4 dd if=$dir/file of=/dev/null bs=128K
log_must zfs set iolimit_op_read=none $fs

log_pass "All the ways of doing I/O are charged once"
