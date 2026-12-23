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
#	zfs_anomalyd takes and holds a snapshot while files are being replaced
#	by random data, and the files not reached by then are whole in it.
#
# STRATEGY:
#	For writing in place, copying and removing, and an encrypted dataset:
#	1. Start the daemon and replace files slowly by random data
#	2. Wait for the notification
#	3. Check that there is a snapshot that cannot be destroyed, and that
#	   the last files in it are what they were
#

verify_runnable "global"

log_assert "Files being encrypted are noticed, and a snapshot is taken"
log_onexit anomalyd_cleanup

typeset how opts dir snap f
for how in scramble_inplace scramble_copy encrypted; do
	opts=""
	[[ $how == encrypted ]] && opts="-o encryption=on -o keyformat=passphrase"
	log_must eval "echo password | zfs create -o compression=lz4 $opts \
	    -o org.openzfs:anomaly=on $ANOMALY_FS"
	dir=$(get_prop mountpoint $ANOMALY_FS)
	log_must make_text $dir 100 512
	log_must cp $dir/doc99.txt $TEST_BASE_DIR/anomaly.orig
	sync_pool $TESTPOOL

	log_must anomalyd_start -l 0
	[[ $how == encrypted ]] && how=scramble_inplace
	for f in $(seq 0 98); do
		log_must $how $dir/doc$f.txt
		sleep 0.3
		notified . && break
	done
	log_must wait_notified "^${ANOMALY_FS}[|]snapshot taken and held[|]"
	log_must anomalyd_stop

	snap=$(cut -d'|' -f3 $ANOMALY_DIR/notified | head -1)
	log_must snapexists $snap
	log_mustnot zfs destroy $snap
	log_must cmp $TEST_BASE_DIR/anomaly.orig \
	    $dir/.zfs/snapshot/${snap#*@}/doc99.txt
	log_note "$(ls $dir/.zfs/snapshot/${snap#*@} | wc -l) files, reached $f"
	log_must rm $TEST_BASE_DIR/anomaly.orig
	log_must anomalyd_cleanup
done

log_pass "Files being encrypted are noticed, and a snapshot is taken"
