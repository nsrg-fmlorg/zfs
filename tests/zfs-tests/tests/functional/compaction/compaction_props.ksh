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
#	The compaction property needs the feature, is off by default, and is
#	inherited.
#

verify_runnable "global"
log_assert "The compaction property needs the feature."
log_onexit compaction_cleanup

compaction_pool 1 12 -o feature@compaction=disabled
log_must zfs create $TESTPOOL/fs
log_must test "$(get_prop compaction $TESTPOOL/fs)" = "off"
log_mustnot zfs set compaction=data $TESTPOOL/fs
log_mustnot zfs set compaction=all $TESTPOOL/fs
log_must zfs set compaction=off $TESTPOOL/fs
log_must zfs inherit compaction $TESTPOOL/fs

log_must zpool set feature@compaction=enabled $TESTPOOL
log_mustnot zfs set compaction=on $TESTPOOL
for value in all data off; do
	log_must zfs set compaction=$value $TESTPOOL
	log_must test "$(get_prop compaction $TESTPOOL/fs)" = "$value"
done

# Volumes have it too.
log_must zfs create -s -V 64M -o volblocksize=4k -o compression=lz4 \
    -o compaction=data $TESTPOOL/vol
block_device_wait /dev/zvol/$TESTPOOL/vol
log_must eval "od -An -v -tx1 /dev/zero | head -c 16M > $COMPACTION_SUMS.vol"
# Repeat each line, for a 4K block to compress to about 1K.
log_must eval "od -An -v -tx1 /dev/urandom | \
    awk '{ print \$0 \$0 \$0 \$0 }' | head -c 16M >> \
    $COMPACTION_SUMS.vol"
log_must dd if=$COMPACTION_SUMS.vol of=/dev/zvol/$TESTPOOL/vol bs=1M
sync_pool $TESTPOOL
log_must test "$(compaction_state)" = "active"
check_pool
block_device_wait /dev/zvol/$TESTPOOL/vol
log_must cmp -n $((32 * 1024 * 1024)) $COMPACTION_SUMS.vol \
    /dev/zvol/$TESTPOOL/vol

log_pass "The compaction property needs the feature."
