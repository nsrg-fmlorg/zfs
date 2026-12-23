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
#	The retention of a file can begin with an event that is told later.
#
# STRATEGY:
#	1. Commit files until an event, and check that they are kept, and that
#	   they keep the file system
#	2. Check who can tell the event, and that the limits apply to it
#	3. Check that the file expires after the event, and not before
#	4. Check that the event is sent, and that a period that is too short
#	   is not received
#

verify_runnable "global"

typeset POOL=${TESTPOOL}event
typeset FS=$POOL/fs
typeset DIR=/$POOL/fs
typeset STREAM=$TEST_BASE_DIR/worm_event.stream
typeset PRINTS=$TEST_BASE_DIR/worm_event.prints

function cleanup
{
	worm_pool_destroy $POOL
	rm -f $STREAM $PRINTS
}

log_onexit cleanup
log_assert "The retention of a file can begin with an event"

worm_pool_create $POOL -O mountpoint=/$POOL
worm_create $FS -o wormretentionmin=2 -o wormretentionmax=1000
log_must zfs snapshot $FS@before
worm_mkcommitted $DIR/file event
log_must test "$(worm_state $DIR/file)" = "waiting"
log_must test "$(worm_remaining $DIR/file)" = "never"
log_mustnot worm_try unlink $DIR/file
log_mustnot eval "echo x >>$DIR/file"
log_must eval "zfs worm fingerprint $DIR/file >$PRINTS"
worm_mkcommitted $DIR/plain 10
log_mustnot zfs worm commit -r event $DIR/plain
log_mustnot zfs worm event -r 10 $DIR/plain
if is_linux; then
	worm_mkfile $DIR/attr
	log_must set_xattr name value $DIR/attr
	log_must zfs worm commit -r event $DIR/attr
	log_must zfs worm event -r 2 $DIR/attr
	log_must chmod 755 $DIR
	log_mustnot user_run nobody zfs worm event -r 10 $DIR/file
fi

# Nothing but the file that waits keeps the file system.
worm_wait_expired $DIR/plain
[[ -f $DIR/attr ]] && worm_wait_expired $DIR/attr
log_must rm -f $DIR/plain $DIR/attr
log_mustnot zfs rollback -r $FS@before
log_mustnot zfs destroy -r $FS
log_must zfs mount $FS

log_must zfs snapshot $FS@waiting
log_must eval "zfs send $FS@waiting >$STREAM"
log_must eval "zfs receive -o readonly=on $POOL/recv <$STREAM"
log_must test "$(worm_state /$POOL/recv/file)" = "waiting"

log_mustnot zfs worm event -r 1 $DIR/file
log_mustnot zfs worm event -r 1001 $DIR/file
log_must test "$(worm_state $DIR/file)" = "waiting"
log_must zfs worm event -r 20 $DIR/file
log_must test "$(worm_state $DIR/file)" = "retained"
log_mustnot zfs worm event -r 2 $DIR/file
log_mustnot zfs worm commit -r 2 $DIR/file
log_mustnot worm_try unlink $DIR/file
log_must zfs worm verify $PRINTS
log_must test $(worm_log_count $POOL event $FS) -ge 1

log_must zfs snapshot $FS@event
log_must eval "zfs send -i @waiting $FS@event >$STREAM"
log_must eval "zfs receive $POOL/recv <$STREAM"
log_must test "$(worm_state /$POOL/recv/file)" = "retained"

# The sender can lower the minimum period, but not what was received with it.
worm_create $POOL/min -o wormretentionmin=200 -o wormretentionmax=1000
worm_mkcommitted /$POOL/min/file event
log_must zfs snapshot $POOL/min@1
log_must eval "zfs send $POOL/min@1 >$STREAM"
log_must eval "zfs receive -o readonly=on $POOL/recvmin <$STREAM"
log_must zfs set wormretentionmin=1 $POOL/min
log_must zfs worm event -r 1 /$POOL/min/file
log_must zfs snapshot $POOL/min@2
log_must eval "zfs send -i @1 $POOL/min@2 >$STREAM"
log_mustnot eval "zfs receive $POOL/recvmin <$STREAM"
log_must test "$(worm_state /$POOL/recvmin/file)" = "waiting"

worm_wait_expired $DIR/file
log_must rm $DIR/file
worm_wait_expired /$POOL/recv/file
log_must zfs destroy -r $POOL/recv
log_must zfs destroy -r $FS

log_pass "The retention of a file can begin with an event"
