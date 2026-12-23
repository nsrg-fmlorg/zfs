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
#	Privileged users can remove retained files in enterprise mode, and only
#	there, and this is recorded.
#
# STRATEGY:
#	1. Remove a file that is retained, and one that is retained forever
#	2. Check that it is in the log
#	3. Check that a hold, compliance mode and missing privilege prevent it
#	4. Check that the file is still protected where it was sent to
#

verify_runnable "global"

typeset POOL=${TESTPOOL}remove
typeset FS=$POOL/fs
typeset DIR=/$POOL/fs
typeset STREAM=$TEST_BASE_DIR/worm_remove.stream

function cleanup
{
	worm_pool_destroy $POOL
	rm -f $STREAM
}

log_onexit cleanup
log_assert "Privileged users can remove retained files in enterprise mode"

worm_pool_create $POOL -O mountpoint=/$POOL
worm_create $FS
worm_mkcommitted $DIR/file 1h
worm_mkcommitted $DIR/forever forever
worm_mkfile $DIR/plain
if is_linux; then
	worm_mkfile $DIR/attr
	log_must set_xattr name value $DIR/attr
	log_must zfs worm commit -r 1h $DIR/attr
	log_must zfs worm remove $DIR/attr
fi
log_must zfs snapshot $FS@a
log_must eval "zfs send $FS@a >$STREAM"
log_must eval "zfs receive -o readonly=on $POOL/recv <$STREAM"

# what must not work
log_mustnot zfs worm remove $DIR/plain
log_must test -f $DIR/plain
log_mustnot worm_try unlink $DIR/file
log_must zfs worm hold $DIR/file
log_mustnot zfs worm remove $DIR/file
log_must test "$(worm_state $DIR/file)" = "held"
log_must zfs worm release $DIR/file
log_must chmod 777 $DIR
if is_linux; then
	log_mustnot user_run nobody zfs worm remove $DIR/file
fi
log_must test "$(worm_state $DIR/file)" = "retained"
typeset before=$(worm_log_count $POOL expire $FS)

log_must zfs worm remove $DIR/file $DIR/forever
log_mustnot test -e $DIR/file
log_mustnot test -e $DIR/forever
log_must test $(worm_log_count $POOL expire $FS) -eq $((before + 2))
log_must zfs worm log -c $POOL

# The copy is retained, whatever happened here.
log_must zfs snapshot $FS@b
log_must eval "zfs send -i @a $FS@b >$STREAM"
log_mustnot eval "zfs receive $POOL/recv <$STREAM"
log_must test "$(worm_state /$POOL/recv/file)" = "retained"

# compliance
log_must zfs create -o worm=compliance $POOL/strict
worm_mkcommitted /$POOL/strict/file 1h
log_mustnot zfs worm remove /$POOL/strict/file
log_must test "$(worm_state /$POOL/strict/file)" = "retained"

log_pass "Privileged users can remove retained files in enterprise mode"
