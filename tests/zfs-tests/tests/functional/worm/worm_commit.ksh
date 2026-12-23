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
#	A file can be committed, its retention can be extended but not
#	shortened, and it can only be removed when it has expired.
#
# STRATEGY:
#	1. Check that nothing can be committed while WORM is off
#	2. Commit a file, extend it, and try to shorten it
#	3. Check the kinds of files that cannot be committed
#	4. Check that an expired file can be removed, but not changed
#

verify_runnable "both"
log_onexit worm_destroy $WORMFS
log_assert "WORM files are retained for the given period"

worm_create
log_must zfs set worm=off $WORMFS
worm_mkfile $WORMDIR/file
log_mustnot zfs worm commit -r 1h $WORMDIR/file
log_must zfs set worm=enterprise $WORMFS

# Without a period or a default there is nothing to retain it for.
log_mustnot zfs worm commit $WORMDIR/file
log_must test "$(worm_state $WORMDIR/file)" = "-"

log_must zfs worm commit -r 1h $WORMDIR/file
log_must test "$(worm_state $WORMDIR/file)" = "retained"
typeset -i left=$(worm_remaining $WORMDIR/file)
log_must test $left -gt 3500
log_must test $left -le 3600
log_mustnot worm_try unlink $WORMDIR/file

log_must zfs worm commit -r 2h $WORMDIR/file
log_must test $(worm_remaining $WORMDIR/file) -gt 7100
log_mustnot zfs worm commit -r 1h $WORMDIR/file
log_must test $(worm_remaining $WORMDIR/file) -gt 7100

for bad in 0 -1 1x 1hh 101y 99999999999999999999 "" 9999999999999999y; do
	log_mustnot zfs worm commit -r "$bad" $WORMDIR/file
done

# things that cannot be committed
log_must mkdir $WORMDIR/dir
log_mustnot zfs worm commit -r 1h $WORMDIR/dir
log_must mkfifo $WORMDIR/fifo
log_mustnot zfs worm commit -r 1h $WORMDIR/fifo
worm_mkfile $WORMDIR/linked
log_must ln $WORMDIR/linked $WORMDIR/linked2
log_mustnot zfs worm commit -r 1h $WORMDIR/linked
log_must rm $WORMDIR/linked2
log_must zfs worm commit -r 1h $WORMDIR/linked
log_mustnot zfs worm commit -r 1h $WORMDIR/nonexistent
log_mustnot zfs worm status /dev/null

# expiry
worm_mkcommitted $WORMDIR/short 3
log_mustnot worm_try unlink $WORMDIR/short
typeset print="$(worm_print $WORMDIR/short)"
worm_wait_expired $WORMDIR/short
log_mustnot worm_try write $WORMDIR/short
log_mustnot worm_try chmod $WORMDIR/short
log_mustnot worm_try rename $WORMDIR/short $WORMDIR/other
worm_verify $WORMDIR/short "$print"

# It can be retained again.
log_must zfs worm commit -r 3 $WORMDIR/short
log_mustnot worm_try unlink $WORMDIR/short
worm_wait_expired $WORMDIR/short
log_must rm $WORMDIR/short

log_pass "WORM files are retained for the given period"
