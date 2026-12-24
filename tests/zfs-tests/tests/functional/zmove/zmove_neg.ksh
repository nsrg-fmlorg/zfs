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
# https://www.illumos.org/license/CDDL.
#

#
# Copyright (c) 2026, Showta Ishizaki
#

. $STF_SUITE/tests/functional/zmove/zmove.kshlib

#
# DESCRIPTION:
#	zmove refuses what it can't move, and leaves the source as it was if the
#	destination has not enough space or a hook fails.
#
# STRATEGY:
#	1. Try to move a file system with children, onto one that exists, and
#	   with bad arguments
#	2. Try with a hook that fails, and with a cutover that takes too long
#

verify_runnable "global"

function cleanup
{
	rm -f $TEST_BASE_DIR/zmove.hook $TEST_BASE_DIR/zmove.hook.log
	cleanup_zmove
}

function stays # arguments
{
	log_mustnot zmove start -a 2 -i 0.1 "$@"
	log_must test "$(get_prop readonly $src)" = off
	log_must test "$(get_prop mounted $src)" = yes
	check_writer
}

log_onexit cleanup
log_assert "zmove refuses what it can't move"

src=$SRCPOOL/refuse
dst=$DSTPOOL/refuse
log_must zfs create $src
mnt=$(get_prop mountpoint $src)
rm -f $LEDGER
start_writer $mnt/file

log_must zfs create $src/child
stays $src $dst
log_must zfs destroy $src/child
log_must zfs create $dst
stays $src $dst
log_must zfs destroy $dst
stays $src $DSTPOOL
stays $src $src
stays $src $DSTPOOL/none/refuse
stays -t 0 $src $dst
stays $src@snap $dst
log_mustnot zmove status $SRCPOOL/none

cat >$TEST_BASE_DIR/zmove.hook <<-'EOF'
	#!/bin/sh
	echo "$*" >>"$0.log"
	[ "$1" != "$FAIL" ] || { sleep "${DELAY:-0}"; exit 1; }
EOF
log_must chmod 755 $TEST_BASE_DIR/zmove.hook
FAIL=prepare stays -H $TEST_BASE_DIR/zmove.hook $src $dst
FAIL=quiesce stays -H $TEST_BASE_DIR/zmove.hook $src $dst
log_must grep -q "^resume $src $dst" $TEST_BASE_DIR/zmove.hook.log
FAIL=quiesce DELAY=30 stays -t 1 -H $TEST_BASE_DIR/zmove.hook $src $dst

log_must zmove abort $src
log_mustnot datasetexists $dst
sleep 1
stop_writer
log_must dataset_move verify $mnt/file $LEDGER

log_pass "zmove refuses what it can't move"
