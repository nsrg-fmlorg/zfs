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
#	A file system with retained files cannot be destroyed or rolled back.
#
# STRATEGY:
#	1. Commit files, and try to destroy and roll back in both modes
#	2. Check that snapshots, and clones without commits, can be destroyed
#	3. Check that nothing is in the way when all files have expired
#

verify_runnable "global"

POOL=worm_dataset
FS=$POOL/fs

log_onexit worm_pool_destroy $POOL
log_assert "File systems with retained files cannot be destroyed"

worm_pool_create $POOL

# enterprise
worm_create $FS
worm_mkcommitted /$FS/file 1h
log_mustnot zfs destroy $FS
log_must zfs mount $FS
log_must zfs snapshot $FS@after
log_must zfs rollback $FS@after
log_must zfs snapshot $FS@before2
worm_mkcommitted /$FS/file2 1h
log_mustnot zfs rollback $FS@before2
log_must test "$(worm_state /$FS/file2)" = "retained"
log_must zfs destroy $FS@before2

# clones
log_must zfs clone $FS@after $POOL/clone
log_must test "$(worm_state /$POOL/clone/file)" = "retained"
log_mustnot worm_try unlink /$POOL/clone/file
log_must zfs destroy $POOL/clone
log_must zfs clone $FS@after $POOL/clone
worm_mkcommitted /$POOL/clone/new 1h
log_mustnot zfs destroy $POOL/clone
log_must zfs mount $POOL/clone
log_must zfs promote $POOL/clone
log_must test "$(worm_state /$POOL/clone/file)" = "retained"
log_mustnot zfs destroy $FS
log_must zfs mount $FS
log_must zfs promote $FS

log_must zfs set worm=off $POOL/clone
log_must zfs destroy $POOL/clone
log_must zfs set worm=off $FS
log_mustnot worm_try unlink /$FS/file
log_must zfs destroy -r $FS

# compliance
log_must zfs create -o worm=compliance $FS
log_must zfs snapshot $FS@before
worm_mkcommitted /$FS/file 30
log_mustnot zfs rollback $FS@before
log_must zfs destroy $FS@before
log_mustnot zfs destroy $FS
log_must zpool export $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
# This has unmounted it.
log_mustnot zfs destroy $FS
log_mustnot zfs destroy $FS
log_must zfs mount $FS
worm_wait_expired /$FS/file
log_must zfs destroy $FS

# A rollback must not lead out of the compliance mode.
log_must zfs create $FS
log_must zfs snapshot $FS@off
log_must zfs set worm=compliance $FS
log_mustnot zfs rollback $FS@off
log_must zfs destroy -r $FS

log_pass "File systems with retained files cannot be destroyed"
