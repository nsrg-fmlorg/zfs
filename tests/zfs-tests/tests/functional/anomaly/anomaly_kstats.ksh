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
# https://opensource.org/license/CDDL-1.0.
#

#
# Copyright (c) 2026 Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/tests/functional/anomaly/anomaly.kshlib
. $STF_SUITE/include/kstat.shlib

#
# DESCRIPTION:
#	The kstats of a dataset count what blocks look like when they are
#	written, overwritten and freed, and how files are renamed.
#
# STRATEGY:
#	1. For compression on and off, and for encryption, write text, write
#	   random data over it, remove files, and check each counter
#	2. Check that random data that was there before is told apart
#	3. Rename files in ways that do and do not count
#	4. Check that counting goes on after a rollback, a receive, an
#	   unmount, and an export
#

verify_runnable "both"

function cleanup
{
	set_tunable32 TXG_TIMEOUT $timeout
	datasetexists $ANOMALY_FS && destroy_dataset $ANOMALY_FS -r
	datasetexists $TESTPOOL/anomaly2 &&
	    destroy_dataset $TESTPOOL/anomaly2 -r
	rm -f $TEST_BASE_DIR/anomaly.stream
}

# mark, and then expect <name> <value> for the change since then
typeset -A base
function counter
{
	typeset val=$(kstat_dataset $ANOMALY_FS $1)

	[[ $val == +([0-9]) ]] || log_fail "no counter $1: '$val'"
	echo $val
}

function mark
{
	typeset c

	sync_pool $TESTPOOL
	for c in blk_written blk_random blk_overwritten blk_ow_random \
	    blk_ow_random_comp blk_freed blk_freed_comp renames renames_ext \
	    renames_ext_bytes removes; do
		base[$c]=$(counter $c)
	done
}

function expect # name value
{
	typeset now

	sync_pool $TESTPOOL
	now=$(counter $1)
	[[ $now == +([0-9]) && ${base[$1]} == +([0-9]) ]] ||
	    log_fail "$1 cannot be read"
	((now - base[$1] == $2)) ||
	    log_fail "$1 is $((now - base[$1])) and not $2"
}

log_assert "Dataset kstats count what blocks look like"
# A block that is still being filled when a txg ends is written twice.
typeset timeout=$(get_tunable TXG_TIMEOUT)
log_onexit cleanup
log_must set_tunable32 TXG_TIMEOUT 3600

typeset -i mb=1048576
typeset opts comp dir=/$ANOMALY_FS
for opts in "compression=lz4" "compression=off" \
    "compression=lz4 -o encryption=on -o keyformat=passphrase"; do
	comp=1
	[[ $opts == *=off* ]] && comp=0
	log_must eval "echo password | zfs create -o recordsize=128k \
	    -o $opts $ANOMALY_FS"
	dir=$(get_prop mountpoint $ANOMALY_FS)
	mark
	log_must make_text $dir 4 1024
	expect blk_written $((4 * mb))
	expect blk_random 0
	expect blk_overwritten 0

	mark
	log_must scramble_inplace $dir/doc0.txt $dir/doc1.txt
	expect blk_written $((2 * mb))
	expect blk_random $((2 * mb))
	expect blk_overwritten $((2 * mb))
	expect blk_ow_random $((2 * mb))
	expect blk_ow_random_comp $((comp * 2 * mb))
	expect blk_freed 0

	# random over random
	mark
	log_must scramble_inplace $dir/doc0.txt
	expect blk_ow_random $mb
	expect blk_ow_random_comp 0

	mark
	log_must rm $dir/doc0.txt $dir/doc2.txt
	expect removes 2
	expect blk_freed $((2 * mb))
	expect blk_freed_comp $((comp * mb))
	expect blk_written 0
	log_must destroy_dataset $ANOMALY_FS
done

log_must zfs create -o compression=lz4 -o recordsize=128k $ANOMALY_FS
dir=$(get_prop mountpoint $ANOMALY_FS)
log_must make_text $dir 5 8
log_must scramble_inplace $dir/doc0.txt $dir/doc1.txt
log_must mkdir $dir/text
log_must eval "head -c 1048576 /dev/zero | tr '\\0' a \
    >$dir/text/doc0.txt"
sync_pool $TESTPOOL
log_must touch $dir/plain $dir/new.part $dir/.a.txt.X1y2 $dir/data
mark
log_must mv $dir/doc0.txt $dir/doc0.txt.locked
log_must mv $dir/doc1.txt $dir/other.locked
log_must mv $dir/data $dir/data.locked
expect renames 3
expect renames_ext 3
expect renames_ext_bytes 16384
# A file that did compress is not one that was encrypted.
mark
log_must mv $dir/text/doc0.txt $dir/text/doc0.txt.locked
expect renames 1
expect renames_ext 0
mark
log_must mv $dir/doc2.txt $dir/letter.txt
log_must mv $dir/new.part $dir/new
log_must mv $dir/.a.txt.X1y2 $dir/a.txt
log_must mv $dir/plain $dir/some.txt
log_must mv $dir/doc3.txt $dir/doc3
log_must mv -f $dir/other.locked $dir/doc4.txt
log_must mkdir $dir/d.x
log_must mv $dir/d.x $dir/d.y
expect renames 6
expect renames_ext 0

# The objset is another one after a rollback or a receive.
log_must zfs snapshot $ANOMALY_FS@a
log_must make_text $dir/sub 1 1024
log_must zfs rollback $ANOMALY_FS@a
mark
log_must make_text $dir/sub 1 1024
expect blk_written $mb

log_must zfs snapshot $ANOMALY_FS@b
log_must eval "zfs send $ANOMALY_FS@a | zfs recv $TESTPOOL/anomaly2"
log_must eval "zfs send -i @a $ANOMALY_FS@b >$TEST_BASE_DIR/anomaly.stream"
log_must eval "zfs recv -F $TESTPOOL/anomaly2 <$TEST_BASE_DIR/anomaly.stream"
typeset -i before=$(kstat_dataset $TESTPOOL/anomaly2 blk_written)
log_must make_text $(get_prop mountpoint $TESTPOOL/anomaly2)/x 1 1024
sync_pool $TESTPOOL
typeset -i after=$(kstat_dataset $TESTPOOL/anomaly2 blk_written)
((after - before == mb)) || log_fail "$((after - before)) after a receive"

log_must zfs unmount $ANOMALY_FS
log_must zfs mount $ANOMALY_FS
mark
log_must make_text $dir/sub2 1 1024
expect blk_written $mb

log_must zpool export $TESTPOOL
log_must zpool import $TESTPOOL
mark
log_must scramble_inplace $dir/sub2/doc0.txt
expect blk_ow_random_comp $mb

log_pass "Dataset kstats count what blocks look like"
