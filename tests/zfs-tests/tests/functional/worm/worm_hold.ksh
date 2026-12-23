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
#	A held file cannot be removed even if it has expired, nor can one that
#	was committed without an end.
#
# STRATEGY:
#	1. Hold files, and check that they outlive their retention
#	2. Check that a hold protects the file system, also from a rollback
#	3. Check that holds are sent, and released on the receiving side by an
#	   incremental stream
#	4. Commit a file forever
#	5. Check that only privileged users can hold and release
#

verify_runnable "global"

typeset POOL=${TESTPOOL}hold
typeset FS=$POOL/fs
typeset DIR=/$POOL/fs
typeset STREAM=$TEST_BASE_DIR/worm_hold.stream

function cleanup
{
	worm_pool_destroy $POOL
	rm -f $STREAM
}

log_onexit cleanup
log_assert "Held files are kept until they are released"

worm_pool_create $POOL -O mountpoint=/$POOL
worm_create $FS
log_must zfs snapshot $FS@before
worm_mkfile $DIR/file
log_mustnot zfs worm hold $DIR/file
log_must zfs worm commit -r 1 $DIR/file
log_mustnot zfs worm release $DIR/file
log_must zfs worm hold $DIR/file
log_mustnot zfs worm hold $DIR/file
sleep 3
log_must test "$(worm_state $DIR/file)" = "held"
log_mustnot worm_try unlink $DIR/file
worm_mkfile $DIR/other
log_mustnot mv -f $DIR/other $DIR/file
log_must mkdir $DIR/dir
log_must touch $DIR/dir/x
log_mustnot mv $DIR/dir $DIR/dir2

# There is nothing else that keeps the file system.
log_mustnot zfs rollback -r $FS@before
log_mustnot zfs destroy -r $FS
log_must zpool export $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
log_must test "$(worm_state $DIR/file)" = "held"
log_mustnot worm_try unlink $DIR/file
log_must test $(worm_log_count $POOL hold $FS) -eq 1

# sending
log_must zfs snapshot $FS@held
log_must eval "zfs send $FS@held >$STREAM"
log_must eval "zfs receive -o readonly=on $POOL/recv <$STREAM"
log_must test "$(worm_state /$POOL/recv/file)" = "held"
log_must eval "zfs receive -o readonly=on $POOL/recv2 <$STREAM"
log_mustnot zfs destroy -r $POOL/recv2
log_must zfs worm release $DIR/file
worm_wait_expired $DIR/file
log_must zfs snapshot $FS@released
log_must eval "zfs send -i @held $FS@released >$STREAM"
log_must eval "zfs receive $POOL/recv <$STREAM"
worm_wait_expired /$POOL/recv/file
log_must zfs destroy -r $POOL/recv

log_must test $(worm_log_count $POOL release $FS) -eq 1
log_must rm $DIR/file

# privilege
worm_mkcommitted $DIR/user 1h
log_must chmod 777 $DIR
if is_linux; then
	log_mustnot user_run nobody zfs worm hold $DIR/user
	log_must zfs worm hold $DIR/user
	log_mustnot user_run nobody zfs worm release $DIR/user
fi

# forever
worm_mkfile $DIR/forever
log_must zfs set wormretentionmax=1000000 $FS
log_mustnot zfs worm commit -r forever $DIR/forever
log_must zfs set wormretentionmax=0 $FS
log_must zfs worm commit -r forever $DIR/forever
log_must test "$(worm_remaining $DIR/forever)" = "never"
log_mustnot zfs worm commit -r 100y $DIR/forever
log_mustnot worm_try unlink $DIR/forever
log_mustnot zfs destroy -r $FS
log_must zfs set worm=off $FS
log_must zfs destroy -r $FS

log_pass "Held files are kept until they are released"
