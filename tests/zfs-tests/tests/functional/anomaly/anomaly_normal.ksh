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
#	zfs_anomalyd stays quiet during ordinary work.
#
# STRATEGY:
#	1. Copy random data, as video or backups are, and replace it
#	2. Compress text and remove the original
#	3. Write, rename and remove text
#	4. Check that there was no alarm and that no snapshot is left
#	5. Check that the same daemon does notice encryption
#

verify_runnable "global"

log_assert "Ordinary work raises no alarm"
log_onexit anomalyd_cleanup

log_must zfs create -o compression=lz4 -o org.openzfs:anomaly=on $ANOMALY_FS
typeset dir=$(get_prop mountpoint $ANOMALY_FS)
log_must anomalyd_start -l 0 -c 5

log_must dd if=/dev/urandom of=$dir/video1 bs=1M count=100 status=none
log_must dd if=/dev/urandom of=$dir/video2 bs=1M count=100 status=none
log_must rm $dir/video1
log_must dd if=/dev/urandom of=$dir/video2 bs=1M count=100 conv=notrunc \
    status=none
sleep 7
log_must make_text $dir/logs 60 1024
log_must gzip $dir/logs/doc*.txt
sleep 7
log_must make_text $dir/src 200 64
for f in $dir/src/*.txt; do
	mv $f ${f%.txt}.c
done
log_must rm -r $dir/src
sleep 10
log_mustnot notified .
log_must test $(count_snaps alarm) -eq 0
log_must test $(count_snaps suspect) -eq 0

log_must make_text $dir/docs 40 1024
sync_pool $TESTPOOL
log_must scramble_inplace $dir/docs/*
log_must wait_notified .

log_pass "Ordinary work raises no alarm"
