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
# Copyright (c) 2026 Showta Ishizaki <zakinko@snowrabbit.org>
#

. $STF_SUITE/tests/functional/compaction/compaction.kshlib

#
# DESCRIPTION:
#	The repair of a packed block leaves the other blocks in its sector
#	alone.
#
# STRATEGY:
#	1. In each shared sector, damage the first block on one device, the
#	   second on another, and so on.  No device has a good copy of the
#	   whole sector then, but there is a good one of each block.
#	2. Scrub the pool, or read the files.  If whole sectors were written
#	   to repair a block, that would spread the damage to the others.
#	3. Check that a (further) scrub doesn't find anything to repair.
#	4. Damage all blocks of a pool without redundancy, and repair them
#	   with a corrective receive, which rewrites them one by one.
#

verify_runnable "global"
log_assert "Repairing a packed block doesn't damage its neighbours."
log_onexit compaction_cleanup

# Damage $3 bytes at offset $2 of the data area of device $1
function damage
{
	log_must eval "dd if=/dev/urandom of=$COMPACTION_VDEV.$1 bs=512 \
	    seek=$(((0x400000 + $2) / 512)) count=$(($3 / 512)) \
	    conv=notrunc 2>/dev/null"
}

# $1: number of devices, $2: how many of them hold parity, 0 for a mirror
function damage_all
{
	typeset -i n=$1 parity=$2 limit=$((4096 * ($2 + 1)))
	typeset -i off len last=-1 turn=0 sector col row damaged=0
	typeset hexoff hexlen

	log_must eval "zdb -e -p $COMPACTION_DIR -ddddd $TESTPOOL/fs | \
	    sed -n 's/.* L0 0:\([0-9a-f]*\):\([0-9a-f]*\) .*/\1 \2/p' > \
	    $COMPACTION_SUMS.dvas"
	while read hexoff hexlen; do
		off=$((16#$hexoff))
		len=$((16#$hexlen))
		((len >= limit)) && continue
		echo $off $((len / (parity + 1)))
	done < $COMPACTION_SUMS.dvas | sort -n > $COMPACTION_SUMS.packed

	while read off len; do
		sector=$((off / 4096))
		((sector != last)) && turn=0
		last=$sector
		if ((parity == 0)); then
			damage $((turn % n)) $off $len
		else
			col=$((sector % n + turn % (parity + 1)))
			row=$((sector / n + col / n))
			damage $((col % n)) $((row * 4096 + off % 4096)) $len
		fi
		turn=$((turn + 1))
		((turn > 1)) && damaged=$((damaged + 1))
	done < $COMPACTION_SUMS.packed
	log_note "sectors with more than one damaged block: $damaged"
	log_must test $damaged -gt 100
}

function test_repair
{
	typeset how=$1 parity=$2
	shift 2

	compaction_pool "$@"
	log_must zfs create -o compaction=data $TESTPOOL/fs
	small_files /$TESTPOOL/fs 200 1000
	small_files /$TESTPOOL/fs 200 2000
	small_files /$TESTPOOL/fs 100 500
	save_sums /$TESTPOOL/fs
	log_must zpool export $TESTPOOL
	damage_all $1 $parity
	log_must zpool import -d $COMPACTION_DIR $TESTPOOL

	if [[ $how == "read" ]]; then
		check_sums /$TESTPOOL/fs
		sync_pool $TESTPOOL
	fi
	log_must zpool scrub -w $TESTPOOL
	log_must zpool status -v $TESTPOOL
	log_must eval "zpool status $TESTPOOL | grep 'with 0 errors'"
	log_mustnot eval "zpool status $TESTPOOL | grep 'repaired 0B'"
	check_sums /$TESTPOOL/fs
	check_scrub
	log_must eval "zpool status $TESTPOOL |
	    grep 'errors: No known data errors'"
	compaction_cleanup
}

function test_corrective_recv
{
	typeset stream=$COMPACTION_SUMS.stream

	compaction_pool 1 12
	log_must zfs create -o compaction=data $TESTPOOL/fs
	small_files /$TESTPOOL/fs 200 1000
	small_files /$TESTPOOL/fs 200 2000
	small_files /$TESTPOOL/fs 100 500
	save_sums /$TESTPOOL/fs
	log_must zfs snapshot $TESTPOOL/fs@snap
	log_must eval "zfs send $TESTPOOL/fs@snap > $stream"
	log_must zpool export $TESTPOOL
	damage_all 1 0
	log_must zpool import -d $COMPACTION_DIR $TESTPOOL
	log_must zpool scrub -w $TESTPOOL
	log_mustnot eval "zpool status $TESTPOOL | grep 'with 0 errors'"

	log_must eval "zfs recv -c $TESTPOOL/fs@snap < $stream"
	log_must zpool scrub -w $TESTPOOL
	log_must eval "zpool status $TESTPOOL | grep 'with 0 errors'"
	check_sums /$TESTPOOL/fs
	compaction_cleanup
}

test_repair scrub 0 2 12 mirror
test_repair read 0 2 12 mirror
test_repair scrub 1 3 12 raidz1
test_repair scrub 2 5 12 raidz2
test_corrective_recv

log_pass "Repairing a packed block doesn't damage its neighbours."
