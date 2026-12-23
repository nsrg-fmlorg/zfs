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
#	With wormautocommit set, files are committed when they have not been
#	changed for that long.
#
# STRATEGY:
#	1. Check that a file is committed, but not while it is being changed,
#	   open for writing, or has a second link
#	2. Check that nothing happens while there is no period to retain it for,
#	   or while the property is off
#	3. Check that the time goes on in the notes over an export, and that a
#	   file which was there before the property was set is committed too
#	4. Check that a rollback does not make it miss a file
#	5. Check what can be done with the property in compliance mode
#

verify_runnable "global"

typeset POOL=${TESTPOOL}auto
typeset FS=$POOL/fs
typeset DIR=/$POOL/fs
typeset writer=""

function cleanup
{
	[[ -n $writer ]] && kill $writer
	worm_pool_destroy $POOL
	log_must restore_tunable WORM_AUTOCOMMIT_INTERVAL
}

function wait_committed # path
{
	typeset i

	for i in {1..60}; do
		[[ $(worm_state $1) == "retained" ]] && return
		sleep 1
	done
	log_fail "$1 was not committed"
}

function not_committed # path
{
	log_must test "$(worm_state $1)" = "-"
}

log_onexit cleanup
log_assert "Files are committed when they are not changed any more"

log_must save_tunable WORM_AUTOCOMMIT_INTERVAL
log_must set_tunable32 WORM_AUTOCOMMIT_INTERVAL 1

worm_pool_create $POOL -O mountpoint=/$POOL
log_must zfs create $FS
worm_mkfile $DIR/before
log_must zfs set worm=enterprise $FS
log_must zfs set wormautocommit=5 $FS

# There is no period yet.
sleep 10
not_committed $DIR/before
log_must zfs set wormretention=3600 $FS

worm_mkfile $DIR/idle
worm_mkfile $DIR/linked
log_must ln $DIR/linked $DIR/linked2
worm_mkfile $DIR/open
worm_mkfile $DIR/busy
exec 9>>$DIR/open
(while :; do echo x >>$DIR/busy; sleep 1; done) &
writer=$!

wait_committed $DIR/idle
wait_committed $DIR/before
log_must test $(worm_remaining $DIR/idle) -gt 3500
log_mustnot worm_try unlink $DIR/idle
sleep 8
not_committed $DIR/busy
not_committed $DIR/open
not_committed $DIR/linked

# When what was in the way is gone they get committed.
kill $writer
writer=""
exec 9>&-
log_must rm $DIR/linked2
wait_committed $DIR/busy
wait_committed $DIR/open
wait_committed $DIR/linked

# It does not extend what is already committed.
worm_mkcommitted $DIR/manual 7200
sleep 10
log_must test $(worm_remaining $DIR/manual) -gt 7000

# The time that has passed is not forgotten.
log_must zfs set wormautocommit=30 $FS
worm_mkfile $DIR/export
sleep 25
not_committed $DIR/export
log_must zpool export $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
typeset -i start=$SECONDS
wait_committed $DIR/export
log_must test $((SECONDS - start)) -lt 25

# A rollback takes back notes too.
log_must zfs set worm=off $FS
log_must zfs destroy -r $FS
log_must zfs create -o worm=enterprise -o wormretention=3600 \
    -o wormautocommit=8 $FS
worm_mkfile $DIR/rolled
log_must zfs snapshot $FS@snap
sleep 4
log_must zfs rollback $FS@snap
wait_committed $DIR/rolled

# Turned off, nothing is committed.
log_must zfs set wormautocommit=0 $FS
worm_mkfile $DIR/off
sleep 12
not_committed $DIR/off

log_must zfs set wormautocommit=100000 $FS
log_must zfs set worm=compliance $FS
log_mustnot zfs set wormautocommit=0 $FS
log_mustnot zfs set wormautocommit=100001 $FS
log_must zfs set wormautocommit=99999 $FS
log_must test $(get_prop wormautocommit $FS) -eq 99999

log_pass "Files are committed when they are not changed any more"
