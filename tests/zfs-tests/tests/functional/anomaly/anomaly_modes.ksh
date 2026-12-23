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
#	zfs_anomalyd does what org.openzfs:anomaly says and no more, limits
#	the number of snapshots, and destroys no snapshot but its own.
#
# STRATEGY:
#	1. Without the property, check that nothing happens
#	2. With monitor, check that there is a notification and no snapshot
#	3. With readonly, check that the dataset is read-only afterwards
#	4. Leave snapshots that look like those of the daemon, raise alarms
#	   until no more snapshots are taken, and check what is there
#	5. Check that a precautionary snapshot goes away
#	6. Check that one left by a daemon that was killed goes as well
#	7. Check that no snapshot is taken when space is short
#

verify_runnable "global"

log_assert "zfs_anomalyd does what it is told and no more"
log_onexit anomalyd_cleanup

typeset dir
function fresh # properties
{
	log_must zfs create -o compression=lz4 "$@" $ANOMALY_FS
	dir=$(get_prop mountpoint $ANOMALY_FS)
}

function attack
{
	log_must make_text $dir/docs 24 1024
	sync_pool $TESTPOOL
	log_must scramble_inplace $dir/docs/*
	sync_pool $TESTPOOL
}

fresh
log_must anomalyd_start -l 0
attack
sleep 5
log_mustnot notified .
log_must anomalyd_cleanup

fresh -o org.openzfs:anomaly=monitor
log_must anomalyd_start -l 0
attack
log_must wait_notified "only monitoring"
log_must test "$(zfs list -H -t snapshot -d 1 $ANOMALY_FS | wc -l)" -eq 0
log_must test "$(get_prop readonly $ANOMALY_FS)" = off
log_must anomalyd_cleanup

fresh -o org.openzfs:anomaly=readonly
log_must anomalyd_start -l 0
attack
log_must wait_notified "snapshot taken and held"
log_must test "$(get_prop readonly $ANOMALY_FS)" = on
log_mustnot touch $dir/file
log_must anomalyd_cleanup

fresh -o org.openzfs:anomaly=on
log_must zfs snapshot $ANOMALY_FS@anomaly-suspect-mine
log_must zfs snapshot -o org.openzfs:anomaly_snapshot=suspect $ANOMALY_FS@mine
log_must anomalyd_start -l 0 -c 2
typeset -i i
for ((i = 0; i < 8; i++)); do
	attack
	sleep 4
done
log_must wait_notified "too many are held"
typeset -i held=$(zfs list -H -o userrefs -t snapshot -d 1 $ANOMALY_FS |
    grep -c 1)
log_must test $held -eq 6
log_must snapexists $ANOMALY_FS@anomaly-suspect-mine
log_must snapexists $ANOMALY_FS@mine
log_must anomalyd_cleanup

fresh -o org.openzfs:anomaly=on
log_must anomalyd_start -l 0 -c 5
log_must make_text $dir 4 1024
sync_pool $TESTPOOL
log_must scramble_inplace $dir/doc*
for i in $(seq 20); do
	(($(count_snaps suspect) == 1)) && break
	sleep 0.5
done
log_must test $(count_snaps suspect) -eq 1
# It stays for as long as this is within the last minute.
sleep 75
log_must test $(count_snaps suspect) -eq 0
log_mustnot notified .
log_must anomalyd_cleanup

# One that is left by a daemon that was killed goes when the next one starts.
fresh -o org.openzfs:anomaly=on
log_must anomalyd_start -l 0
log_must make_text $dir 4 1024
sync_pool $TESTPOOL
log_must scramble_inplace $dir/doc*
for i in $(seq 20); do
	(($(count_snaps suspect) == 1)) && break
	sleep 0.5
done
log_must test $(count_snaps suspect) -eq 1
log_must kill -9 $(<$ANOMALY_DIR/pid)
log_must rm $ANOMALY_DIR/pid
sleep 3
log_must anomalyd_start -l 0 -c 2
log_must test $(count_snaps suspect) -eq 0
log_must anomalyd_cleanup

fresh -o org.openzfs:anomaly=on
log_must zfs set quota=400M $ANOMALY_FS
log_must make_text $dir/docs 24 1024
sync_pool $TESTPOOL
# 15M is less than 5%, and enough to write over ten files.
i=$(($(get_prop available $ANOMALY_FS) / 1048576 - 15))
log_must dd if=/dev/urandom of=$dir/fill bs=1M count=$i status=none
sync_pool $TESTPOOL
log_must anomalyd_start -l 0
log_must scramble_inplace $dir/docs/doc?.txt
log_must wait_notified "space is short"
log_must test "$(count_snaps '(alarm|suspect)')" -eq 0

log_pass "zfs_anomalyd does what it is told and no more"
