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
#	Replaying the ZIL neither breaks WORM files, nor is it stopped by them.
#
# STRATEGY:
#	1. Commit files, one of which expires
#	2. Freeze the pool, remove the expired file, and change others
#	3. Export and import, and check the result of the replay
#

verify_runnable "global"

POOL=worm_replay
FS=$POOL/fs
SLOG=$TEST_BASE_DIR/worm_replay_log.vdev

function cleanup
{
	worm_pool_destroy $POOL worm_replay_log
}
log_onexit cleanup
log_assert "The ZIL can be replayed on a file system with WORM files"

worm_pool_create $POOL
log_must truncate -s 128m $SLOG
log_must zpool add $POOL log $SLOG
worm_create $FS -o sync=always

# Without this there is no ZIL header, and nothing would be replayed.
log_must dd if=/dev/zero of=/$FS/first conv=fdatasync,fsync bs=1 count=1

worm_mkcommitted /$FS/expired 1
worm_mkfile /$FS/plain
worm_mkcommitted /$FS/file 1h
typeset print="$(worm_print /$FS/file)"
worm_wait_expired /$FS/expired
log_must zpool sync $POOL

log_must zpool freeze $POOL
log_must rm /$FS/expired
log_must mv /$FS/plain /$FS/renamed
worm_mkfile /$FS/new
typeset new="$(xxh128digest /$FS/new)"
log_mustnot worm_try unlink /$FS/file

log_must zfs unmount $FS
log_must zpool export $POOL
log_must zpool import -f -d $TEST_BASE_DIR $POOL

log_mustnot test -e /$FS/expired
log_must test -f /$FS/renamed
log_must test "$(xxh128digest /$FS/new)" = "$new"
worm_verify /$FS/file "$print"
log_must test "$(worm_state /$FS/file)" = "retained"
log_mustnot worm_try unlink /$FS/file


# The removal has one record, no matter that it was done twice.
log_must test $(worm_log_count $POOL remove $FS) -eq 1
log_must eval "zfs worm log $POOL | grep ' remove ok .* replay'"

log_pass "The ZIL can be replayed on a file system with WORM files"
