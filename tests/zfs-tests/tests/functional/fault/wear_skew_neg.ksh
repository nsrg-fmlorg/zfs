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
# Disks are left alone unless wear_skew asks for a replacement and there is
# a suitable spare.
#
# STRATEGY:
# 1. Verify which values and vdevs wear_skew and wear_limit accept, and that
#    they are kept over export and import
# 2. Verify that nothing happens while wear_skew is not set, or is 0
# 3. Verify that nothing happens for disks with no or an invalid wear
# 4. Verify that a spare without a known low wear is not used
# 5. Verify that nothing is replaced without ZED_WEAR_SKEW_REPLACE
#

verify_runnable "global"

zedrc_backup=$(zed_rc_backup)

function cleanup
{
	wear_cleanup $zedrc_backup
}

# Scrub, and verify the exit code and that all disks are still in use.
function look_and_keep # exit
{
	typeset disk

	scrub_and_look
	log_must test "$(last_exit)" = $1
	for disk in ${disks[@]}; do
		log_must has_vdev $disk
	done
	log_mustnot has_vdev $SPARE_FILE
}

log_assert "Disks are replaced for wear only when they should be"
log_onexit cleanup

wear_setup 1
set -A disks $VDEV_FILES
unset disks[4]
log_must truncate -s $MINVDEVSIZE ${disks[@]} $SPARE_FILE
log_must zpool create -f $TESTPOOL raidz ${disks[@]} spare $SPARE_FILE

# 1. Values
for vdev in root-0 raidz1-0; do
	log_must zpool set wear_skew=0 $TESTPOOL $vdev
	log_must zpool set wear_skew=50 $TESTPOOL $vdev
	log_mustnot zpool set wear_skew=51 $TESTPOOL $vdev
	log_mustnot zpool set wear_skew=-1 $TESTPOOL $vdev
	log_must zpool set wear_limit=1 $TESTPOOL $vdev
	log_must zpool set wear_limit=100 $TESTPOOL $vdev
	log_mustnot zpool set wear_limit=0 $TESTPOOL $vdev
	log_mustnot zpool set wear_limit=101 $TESTPOOL $vdev
	log_must test "$(get_vdev_prop wear_skew $TESTPOOL $vdev)" = 50
	log_must test "$(get_vdev_prop wear_limit $TESTPOOL $vdev)" = 100
done
log_mustnot zpool set wear_skew=5 $TESTPOOL ${disks[0]}
log_mustnot zpool set wear_limit=5 $TESTPOOL ${disks[0]}
log_must zpool export $TESTPOOL
log_must zpool import -d $TEST_BASE_DIR $TESTPOOL
log_must test "$(get_vdev_prop wear_skew $TESTPOOL raidz1-0)" = 50
log_must test "$(get_vdev_prop wear_limit $TESTPOOL raidz1-0)" = 100
for vdev in root-0 raidz1-0; do
	log_must zpool set wear_skew=none $TESTPOOL $vdev
	log_must zpool set wear_limit=none $TESTPOOL $vdev
	log_must test "$(get_vdev_prop wear_skew $TESTPOOL $vdev)" = "-"
done

# 2. Not set, and switched off for the vdev
set_wear 99% ${disks[@]}
set_wear 0% $SPARE_FILE
look_and_keep 2
log_must zpool set wear_skew=5 $TESTPOOL root-0
log_must zpool set wear_skew=0 $TESTPOOL raidz1-0
look_and_keep 3
log_must zpool set wear_skew=none $TESTPOOL raidz1-0

# 3. No valid wear
for wear in "" "-" "99" "-99%" "256%" "1000%" "9 9%" "99%%" "x99%"; do
	set_wear "$wear" ${disks[@]}
	look_and_keep 3
done

# 4. The spare is as worn as the disks, or its wear is not known
set_wear 99% ${disks[@]}
for wear in "" "95%" "99%"; do
	set_wear "$wear" $SPARE_FILE
	look_and_keep 0
	log_must test \
	    "$(get_vdev_prop $RETIRE_PROP $TESTPOOL ${disks[0]})" != on
done

# 5. Only a notification
set_wear 0% $SPARE_FILE
zed_rc_set ZED_WEAR_SKEW_REPLACE 0
look_and_keep 0

# The root vdev's setting is enough once the ZED may replace disks.
zed_rc_set ZED_WEAR_SKEW_REPLACE 1
scrub_and_look
log_must wait_gone ${disks[0]}
log_must has_vdev $SPARE_FILE

log_pass "Disks are replaced for wear only when they should be"
