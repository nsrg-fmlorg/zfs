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

. $STF_SUITE/tests/functional/worm/worm.kshlib

#
# DESCRIPTION:
#	What is done to WORM files and file systems is recorded in a log that
#	nobody can change.
#
# STRATEGY:
#	1. Do everything that has to be recorded, and count the records
#	2. Check that names cannot break the output, and that those of encrypted
#	   files are not given away
#	3. Check that the log survives an export, and has no damage
#	4. Check that it can only be read with privilege
#	5. Check that nothing can be done without a record when it is full
#

verify_runnable "global"

typeset POOL=${TESTPOOL}log
typeset FS=$POOL/fs
typeset DIR=/$POOL/fs
typeset KEY=$TEST_BASE_DIR/worm_log.key
typeset OUT=$TEST_BASE_DIR/worm_log.out

function cleanup
{
	log_must restore_tunable WORM_LOG_MAX_BYTES
	worm_pool_destroy $POOL
	rm -f $KEY $OUT
}

function count # operation expected [dataset]
{
	log_must test $(worm_log_count $POOL $1 ${3:-$FS}) -eq $2
}

log_onexit cleanup
log_assert "Everything done to WORM files is recorded"
log_must save_tunable WORM_LOG_MAX_BYTES

worm_pool_create $POOL -O mountpoint=/$POOL
log_must test "$(zfs worm log -c $POOL | awk '{print $1}')" = "0"
log_must zfs create -o worm=enterprise $FS
count create 1

log_must zfs set wormretentionmax=1000000 $FS
count set 1
log_must eval "zfs worm log $POOL | \
    grep 'property=wormretentionmax old=0 new=1000000'"

# files
worm_mkcommitted $DIR/file 1h
log_must zfs worm commit -r 2h $DIR/file
count commit 1
count extend 1
log_must eval "zfs worm log $POOL | \
    grep ' $(id -un) commit .* path=/file period=3600 '"
log_mustnot worm_try unlink $DIR/file
count remove 0

worm_mkcommitted $DIR/short 1
worm_mkcommitted $DIR/replaced 1
worm_wait_expired $DIR/replaced
log_must rm $DIR/short
worm_mkfile $DIR/new
log_must mv -f $DIR/new $DIR/replaced
count remove 2
log_must eval "zfs worm log $POOL | grep ' remove .* path=/replaced'"

# file systems
log_must zfs snapshot $FS@a
log_must zfs create $POOL/recv
log_must zfs destroy $POOL/recv
log_must eval "zfs send $FS@a >$OUT"
log_must eval "zfs receive $POOL/recv <$OUT"
count receive 1 $POOL/recv
log_must zfs snapshot $POOL/recv@b
log_must zfs rollback $POOL/recv@b
count rollback 1 $POOL/recv
log_must zfs set worm=off $POOL/recv
log_must zfs destroy -r $POOL/recv
count destroy 1 $POOL/recv

# names
typeset evil=$DIR/$'a\n9 b\e[2J'
worm_mkcommitted "$evil" 1h
log_must eval "zfs worm log $POOL | grep -F 'path=/a\\0129 b\\033[2J'"
log_must eval "zfs worm log -j $POOL | \
    jq -e '.complete and (.records | length > 10)'"
log_must eval "echo 12345678 >$KEY"
log_must zfs create -o encryption=on -o keyformat=passphrase \
    -o keylocation=file://$KEY -o worm=enterprise $POOL/secret
worm_mkcommitted /$POOL/secret/hidden 1h
count commit 1 $POOL/secret
log_mustnot eval "zfs worm log $POOL | grep hidden"

# It is still all there.
typeset sum="$(zfs worm log -c $POOL)"
log_must zpool export $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
log_must test "$(zfs worm log -c $POOL)" = "$sum"
log_must zpool scrub -w $POOL
log_must check_pool_status $POOL errors "No known data errors"
log_must eval "zdb -d $POOL >/dev/null"

if is_linux; then
	log_mustnot user_run nobody zfs worm log $POOL
fi

# Fill it.
worm_mkcommitted $DIR/last 1
worm_wait_expired $DIR/last
sum="$(zfs worm log -c $POOL)"
log_must set_tunable64 WORM_LOG_MAX_BYTES 1
worm_mkfile $DIR/toomuch
log_mustnot zfs worm commit -r 1h $DIR/toomuch
log_must test "$(worm_state $DIR/toomuch)" = "-"
log_mustnot worm_try unlink $DIR/last
log_mustnot zfs set wormretentionmax=0 $FS
log_mustnot zfs create -o worm=enterprise $POOL/none
log_must rm $DIR/toomuch
log_must test "$(zfs worm log -c $POOL)" = "$sum"
log_must set_tunable64 WORM_LOG_MAX_BYTES 1000000
log_must rm $DIR/last

log_pass "Everything done to WORM files is recorded"
