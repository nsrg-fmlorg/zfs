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
#	When the space map of the shared sectors can't be read, their space is
#	not freed, but everything else goes on.
#
# STRATEGY:
#	1. Write files, and remove every other one of some of them, so that
#	   the space map gets longer than one block.
#	2. Make reads of the first block of the map fail, and remove the rest
#	   of those files.
#	3. Check that this was noticed, and that the pool still works.
#	4. Import the pool again, and check that it works with a map that
#	   misses what happened in the meantime.
#

verify_runnable "global"

function cleanup
{
	log_must zinject -c all
	log_must restore_tunable COMPACTION_RECLAIM_PCT
	log_must save_tunable COMPACTION_RECLAIM_PCT
	compaction_cleanup
}

log_assert "An unreadable map of shared sectors only costs space."
log_onexit cleanup

# Print the object numbers of the space maps of the exported pool.
function region_maps
{
	zdb -e -p $COMPACTION_DIR -m $TESTPOOL |
	    awk '$1 == "vdev" && $3 == "spacemap" { print $4 }'
}

compaction_pool 1 12
log_must zfs create -o compaction=all $TESTPOOL/fs
typeset dir=/$TESTPOOL/fs

mixed_files $dir/keep
save_sums $dir/keep
log_must set_tunable32 COMPACTION_RECLAIM_PCT 100
small_files $dir/gone 8000 1000
log_must eval "find $dir/gone -type f -name '*[acegikmoqsuwy]' | xargs rm"
sync_pool $TESTPOOL

log_must zpool export $TESTPOOL
typeset maps=$(region_maps)
log_note "space maps: $maps"
log_must test -n "$maps"
log_must zpool import -d $COMPACTION_DIR $TESTPOOL
for map in $maps; do
	# zinject takes hexadecimal numbers.
	log_must zinject -b $(printf '0:%x:0:0' $map) $TESTPOOL
done

log_must set_tunable32 COMPACTION_RECLAIM_PCT 0
log_must rm -rf $dir/gone
sync_a_few
log_must eval "kstat dbgmsg | grep '$TESTPOOL: compaction map of vdev'"
log_must test "$(compaction_state)" = "active"
check_sums $dir/keep

# New blocks may go to the same sectors' regions, and be freed again.
mixed_files $dir/more
save_sums $dir/more .more
log_must zinject -c all
log_must zpool export $TESTPOOL
log_must zpool import -d $COMPACTION_DIR $TESTPOOL
check_sums $dir/keep
check_sums $dir/more .more
log_must rm -rf $dir/more
sync_a_few
check_sums $dir/keep
check_scrub

log_pass "An unreadable map of shared sectors only costs space."
