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
#	The WORM clock only depends on how long the pool is imported.
#
# STRATEGY:
#	1. Check that the clock advances, also while unmounted
#	2. Change the system clock, and check that it makes no difference
#	3. Check that a clone has the clock of its origin
#	4. Export the pool, wait, and check that no time has passed
#	5. Leave the pool without a final sync, and check that the clock did
#	   not advance
#

verify_runnable "global"

POOL=worm_clock
FS=$POOL/fs
typeset -i offset=0

function cleanup
{
	((offset != 0)) && set_date $((-offset))
	worm_pool_destroy $POOL
}

function set_date # seconds
{
	typeset -i t=$(($(date +%s) + $1))

	if is_linux; then
		date -s @$t >/dev/null
	else
		date -f %s $t >/dev/null
	fi
}

log_onexit cleanup
log_assert "The WORM clock only advances while the pool is imported"

worm_pool_create $POOL
log_must test "$(get_prop wormclock $POOL)" = "-"
worm_create $FS
typeset -i t0=$(worm_clock $FS)
log_must test $t0 -le 5
log_must zfs unmount $FS
sleep 6
log_must zfs mount $FS
typeset -i t1=$(worm_clock $FS)
log_must test $((t1 - t0)) -ge 5

# A file system that gets WORM later has its own clock.
worm_create $POOL/later
log_must test $(worm_clock $POOL/later) -lt $t1

worm_mkcommitted /$FS/file 300

# A clone has the files of its origin, and so the same time.
log_must zfs snapshot $FS@clone
log_must zfs clone -o mountpoint=/$POOL/clone $FS@clone $POOL/clone
typeset -i clone=$(worm_clock $POOL/clone)
log_must test $clone -ge $t1
log_must test $clone -le $(worm_clock $FS)
log_must test "$(worm_state /$POOL/clone/file)" = "retained"

# Longer than the retention, but not than what test-runner allows for a test, as
# it goes by the system clock on FreeBSD.
offset=400
log_must set_date $offset
log_must test $(worm_remaining /$FS/file) -gt 200
log_mustnot worm_try unlink /$FS/file
log_must set_date $((-2 * offset))
offset=$((-offset))
log_must test $(worm_remaining /$FS/file) -gt 200
log_must test $(worm_remaining /$FS/file) -le 300
log_must set_date $((-offset))
offset=0

# There is more to be stored at the export than what importing takes.
sleep 20
typeset -i before=$(worm_clock $FS)
log_must zpool export $POOL
sleep 20
log_must zpool import -d $TEST_BASE_DIR $POOL
typeset -i after=$(worm_clock $FS)
log_note "before export $before, after import $after"
log_must test $after -ge $before
log_must test $((after - before)) -lt 15
log_mustnot worm_try unlink /$FS/file

# as after a crash
log_note "left before $(worm_remaining /$FS/file)"
log_must zpool export -F $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
log_must test "$(worm_state /$FS/file)" = "retained"
log_note "left after $(worm_remaining /$FS/file)"
log_mustnot worm_try unlink /$FS/file

log_must zpool scrub -w $POOL
log_must check_pool_status $POOL "errors" "No known data errors"

log_pass "The WORM clock only advances while the pool is imported"
