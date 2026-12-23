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
# Copyright (c) 2026, Showta Ishizaki <zakinko@snowrabbit.org>
#

. $STF_SUITE/tests/functional/worm/worm.kshlib

#
# DESCRIPTION:
#	A pool cannot be rewound to a checkpoint if that would lose files that
#	are retained in compliance mode.
#
# STRATEGY:
#	1. Take a checkpoint, commit a file, and try to rewind
#	2. Check that a read-only import of the checkpoint works
#	3. Check that the rewind works once the file has expired
#

verify_runnable "global"

POOL=worm_checkpoint
FS=$POOL/fs

log_onexit worm_pool_destroy $POOL
log_assert "Rewinding to a checkpoint does not lose retained files"

worm_pool_create $POOL
log_must zfs create -o worm=compliance $FS
log_must zpool checkpoint $POOL
worm_mkcommitted /$FS/file 40
log_must zpool export $POOL

log_mustnot zpool import -d $TEST_BASE_DIR --rewind-to-checkpoint $POOL
log_must zpool import -d $TEST_BASE_DIR -o readonly=on \
    --rewind-to-checkpoint $POOL
log_mustnot test -e /$FS/file
log_must zpool export $POOL

log_must zpool import -d $TEST_BASE_DIR $POOL
log_must test "$(worm_state /$FS/file)" = "retained"
worm_wait_expired /$FS/file
log_must zpool export $POOL
log_must zpool import -d $TEST_BASE_DIR --rewind-to-checkpoint $POOL
log_mustnot test -e /$FS/file

log_pass "Rewinding to a checkpoint does not lose retained files"
