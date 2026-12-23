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
#	The path of a retained file cannot be changed by renaming a directory.
#
# STRATEGY:
#	1. Commit a file in a directory, and try to rename its parents
#	2. Check that the same works for empty directories and other files
#	3. Check that it works again once everything has expired
#

verify_runnable "both"
log_onexit worm_destroy $WORMFS
log_assert "Directories with retained files cannot be renamed"

worm_create
log_must mkdir -p $WORMDIR/a/b/c $WORMDIR/empty
log_must mv $WORMDIR/a/b $WORMDIR/a/b2
worm_mkcommitted $WORMDIR/a/b2/c/file 15
worm_mkfile $WORMDIR/plain

log_mustnot mv $WORMDIR/a/b2/c $WORMDIR/a/b2/c2
log_mustnot mv $WORMDIR/a $WORMDIR/z
log_mustnot mv $WORMDIR/a/b2 $WORMDIR/empty/b2
log_must mv $WORMDIR/empty $WORMDIR/empty3
log_must mv $WORMDIR/plain $WORMDIR/a/b2/c/plain
if is_linux; then
	log_mustnot worm_try exchange $WORMDIR/a $WORMDIR/empty3
	log_mustnot worm_try exchange $WORMDIR/empty3 $WORMDIR/a
fi
log_must test -f $WORMDIR/a/b2/c/file

worm_wait_expired $WORMDIR/a/b2/c/file
log_must mv $WORMDIR/a/b2 $WORMDIR/a/b
log_must rm $WORMDIR/a/b/c/file

log_pass "Directories with retained files cannot be renamed"
