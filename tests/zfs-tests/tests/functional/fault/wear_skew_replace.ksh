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
# Copyright (c) 2026 by Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/tests/functional/fault/wear_skew.kshlib

#
# DESCRIPTION:
# SSDs with equal wear are replaced one after the other, wear_skew apart.
#
# STRATEGY:
# 1. Create a pool of four disks and two spares, with wear_skew=5 and
#    wear_limit=90, so that the first disk is due at 90 - 3 * 5 = 75%
# 2. Verify that nothing happens at 74%
# 3. Verify that one disk is replaced at 75%, and that the replacement is
#    completed after an export and import in the middle of the resilver
# 4. Verify that the next disk is not replaced before 80%
# 5. Verify the data
#

verify_runnable "global"

zedrc_backup=$(zed_rc_backup)

function cleanup
{
	wear_cleanup $zedrc_backup
}

log_assert "Worn disks are replaced wear_skew apart"
log_onexit cleanup

wear_setup 1
set -A disks $VDEV_FILES
unset disks[4]
spares="$SPARE_FILE $SPARE_FILE.2"

for type in raidz1 raidz2 "mirror" "draid1:2d:4c"; do
	log_must truncate -s $MINVDEVSIZE ${disks[@]} $spares
	log_must zpool create -f $TESTPOOL $type ${disks[@]} spare $spares
	top=$(zpool get -Hp -o value parent $TESTPOOL ${disks[0]})
	log_must zpool set wear_skew=5 $TESTPOOL $top
	log_must zpool set wear_limit=90 $TESTPOOL $top
	log_must file_write -o create -f /$TESTPOOL/file -b 1048576 -c 32 -d R
	sum=$(xxh128digest /$TESTPOOL/file)

	# 2. One percent before the first disk is due
	set_wear 74% ${disks[@]}
	set_wear 0% $spares
	scrub_and_look
	log_must test "$(last_exit)" = 3
	log_must has_vdev ${disks[0]}

	# 3. The first disk is due
	set_wear 75% ${disks[@]}
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
	log_must zpool scrub $TESTPOOL
	runs=$(wear_runs)
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	log_must zpool wait -t scrub $TESTPOOL
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 1
	log_must wait_wear_run $runs
	log_must has_vdev $SPARE_FILE
	log_must has_vdev ${disks[0]}
	log_must test "$(get_vdev_prop $RETIRE_PROP $TESTPOOL ${disks[0]})" = on
	log_must wait_wear_idle
	log_must zpool export $TESTPOOL
	log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
	log_must has_vdev ${disks[0]}
	log_must set_tunable32 SCAN_SUSPEND_PROGRESS 0
	log_must wait_gone ${disks[0]}
	log_must wait_wear_idle
	log_must has_vdev $SPARE_FILE
	log_mustnot eval "zpool status $TESTPOOL | grep -q ' spare-[0-9]'"
	for disk in ${disks[@]:1}; do
		log_must has_vdev $disk
	done

	# 4. The second disk is due 5% later
	set_wear 79% ${disks[@]}
	scrub_and_look
	log_must test "$(last_exit)" = 3
	log_must has_vdev ${disks[1]}
	set_wear 80% ${disks[@]}
	scrub_and_look
	log_must wait_gone ${disks[1]}
	log_must wait_wear_idle
	log_must has_vdev $SPARE_FILE.2
	log_must has_vdev ${disks[2]}
	log_must has_vdev ${disks[3]}

	# 5. All data is still there
	log_must check_state $TESTPOOL "" "ONLINE"
	log_must zpool export $TESTPOOL
	log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
	log_must test "$(xxh128digest /$TESTPOOL/file)" = "$sum"
	log_must zpool scrub -w $TESTPOOL
	log_must check_pool_status $TESTPOOL "errors" "No known data errors"

	log_must zpool destroy $TESTPOOL
	log_must rm -f ${disks[@]} $spares
done

log_pass "Worn disks are replaced wear_skew apart"
