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

#
# DESCRIPTION:
#	zfs_anomalyd withstands bad state files, and datasets and pools that
#	come and go, and keeps the time it started to learn.
#
# STRATEGY:
#	1. Start the daemon with no, damaged, random, and huge state files
#	2. While it runs, unmount, rename, roll back, export and import
#	3. Check that it still notices encryption, under the new name
#	4. Restart it, and check that learning did not begin again
#

verify_runnable "global"

function cleanup
{
	poolexists $TESTPOOL || zpool import $TESTPOOL
	datasetexists $TESTPOOL/renamed &&
	    zfs rename $TESTPOOL/renamed $ANOMALY_FS
	anomalyd_cleanup
}

log_assert "zfs_anomalyd withstands bad state files and changing datasets"
log_onexit cleanup

log_must zfs create -o compression=lz4 -o org.openzfs:anomaly=on $ANOMALY_FS
typeset dir=$(get_prop mountpoint $ANOMALY_FS)
typeset state=$ANOMALY_DIR/state
typeset max=18446744073709551615

log_must mkdir -p $ANOMALY_DIR
log_must anomalyd_start
log_must anomalyd_stop
log_must grep -q "^$(get_prop guid $ANOMALY_FS) " $state

log_must eval "head -c 100000 /dev/urandom >$state"
log_must anomalyd_start
log_must anomalyd_stop
log_must eval "{ echo 'zfs_anomalyd 1'; head -c 100000 /dev/urandom; } >$state"
log_must anomalyd_start
log_must anomalyd_stop
log_must eval "{ echo 'zfs_anomalyd 1'; echo 1 2 3; echo -1 -1 -1 -1 -1 -1; \
    echo $max $max $max $max $max $max; seq 200000; } >$state"
log_must anomalyd_start
log_must anomalyd_stop

# It started to learn long ago.
log_must eval "{ echo 'zfs_anomalyd 1'; \
    echo $(get_prop guid $ANOMALY_FS) 1000000 0 0 0 0; } >$state"
log_must anomalyd_start
log_must make_text $dir 24 1024
log_must zfs snapshot $ANOMALY_FS@a
log_must zfs unmount $ANOMALY_FS
sleep 2
log_must zfs rename $ANOMALY_FS $TESTPOOL/renamed
log_must zfs mount $TESTPOOL/renamed
log_must zfs rollback $TESTPOOL/renamed@a
sleep 2
log_must zpool export $TESTPOOL
sleep 2
log_must zpool import $TESTPOOL
log_must kill -HUP $(<$ANOMALY_DIR/pid)
sleep 3
dir=$(get_prop mountpoint $TESTPOOL/renamed)
log_must scramble_inplace $dir/doc*
log_must wait_notified "^$TESTPOOL/renamed[|]snapshot taken and held"
log_must anomalyd_stop
log_must grep -q "^$(get_prop guid $TESTPOOL/renamed) 1000000 " $state

log_pass "zfs_anomalyd withstands bad state files and changing datasets"
