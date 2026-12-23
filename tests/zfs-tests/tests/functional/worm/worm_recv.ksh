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
#	Receiving a stream does not remove or replace files that are retained
#	on the receiving side.
#
# STRATEGY:
#	1. Have files expire on the sending side but not on the receiving side
#	2. Remove, or replace them there, and send that
#	3. Commit files on the receiving side, and force a receive
#	4. Replace a file system by an unrelated one
#	5. Reuse the object of a retained file for another one that is retained
#	   for longer
#

verify_runnable "global"

SRC=$TESTPOOL/src
DST=$TESTPOOL/dst
STREAM=$TEST_BASE_DIR/worm_recv.stream

function cleanup
{
	worm_destroy $SRC $DST
	rm -f $STREAM
}
log_onexit cleanup
log_assert "Receiving does not remove or replace retained files"

worm_create $SRC
worm_mkcommitted /$SRC/file 25
typeset print="$(xxh128digest /$SRC/file)"
log_must zfs snapshot $SRC@1

#
# The clock of the received file system starts where that of the other was when
# the stream was made, so the file will expire later there.
#
log_must eval "zfs send $SRC@1 > $STREAM"
log_must sleep 15
log_must eval "zfs recv -o atime=off $DST < $STREAM"

worm_wait_expired /$SRC/file
log_must test "$(worm_state /$DST/file)" = "retained"
log_must rm /$SRC/file
worm_mkfile /$SRC/other
log_must zfs snapshot $SRC@2
log_mustnot eval "zfs send -i @1 $SRC@2 | zfs recv $DST"
log_mustnot eval "zfs send -i @1 $SRC@2 | zfs recv -F $DST"
log_mustnot eval "zfs send $SRC@2 | zfs recv -F $DST"
log_must test "$(xxh128digest /$DST/file)" = "$print"
log_mustnot snapexists $DST@2

worm_wait_expired /$DST/file
log_must eval "zfs send -i @1 $SRC@2 | zfs recv $DST"
log_mustnot test -e /$DST/file
log_must test -f /$DST/other

# What was committed on the receiving side would be lost.
worm_mkcommitted /$DST/local 20
worm_mkfile /$SRC/more
log_must zfs snapshot $SRC@3
log_mustnot eval "zfs send -i @2 $SRC@3 | zfs recv -F $DST"
log_must test "$(worm_state /$DST/local)" = "retained"
worm_wait_expired /$DST/local
log_must eval "zfs send -i @2 $SRC@3 | zfs recv -F $DST"
log_mustnot test -e /$DST/local

worm_destroy $DST
worm_create $DST
worm_mkcommitted /$DST/local 1h
log_mustnot eval "zfs send $SRC@3 | zfs recv -F $DST"
log_must test "$(worm_state /$DST/local)" = "retained"

# Everything that was retained still is, but it is not the same file.
worm_destroy $SRC $DST
worm_create $SRC
worm_mkcommitted /$SRC/file 60
typeset object=$(ls -i /$SRC/file | awk '{ print $1 }')
print="$(xxh128digest /$SRC/file)"
log_must zfs snapshot $SRC@1
log_must eval "zfs send $SRC@1 > $STREAM"
log_must sleep 50
log_must eval "zfs recv -o atime=off $DST < $STREAM"
worm_wait_expired /$SRC/file
log_must rm /$SRC/file
sync_pool $TESTPOOL
log_must zfs unmount $SRC
log_must zfs mount $SRC
typeset name=""
for i in {1..2000}; do
	: >/$SRC/new$i
	((i % 200 == 0)) || continue
	name=$(ls -i /$SRC | awk -v o=$object '$1 == o { print $2 }')
	[[ -n $name ]] && break
done
log_must test -n "$name"
worm_mkcommitted /$SRC/$name 1h
log_must zfs snapshot $SRC@2
log_must test "$(worm_state /$DST/file)" = "retained"
log_mustnot eval "zfs send -i @1 $SRC@2 | zfs recv -F $DST"
log_must test "$(xxh128digest /$DST/file)" = "$print"

log_pass "Receiving does not remove or replace retained files"
