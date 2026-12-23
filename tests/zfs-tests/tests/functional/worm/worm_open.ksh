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
#	A file that is open for writing while it is committed cannot be
#	changed afterwards, and one that is mapped for writing cannot be
#	committed.
#
# STRATEGY:
#	1. Open the file, commit it, and then try to change it
#	2. Map the file, try to commit it, and check that it is not
#

verify_runnable "both"
log_onexit worm_destroy $WORMFS
log_assert "Descriptors from before the commit cannot be used for changes"

typeset ops="write append ftruncate extend mmap mprotect copy fchmod flags
    punch"
is_linux && ops+=" clone fallocate"

worm_create
worm_mkfile $WORMDIR/other
for op in $ops; do
	worm_mkfile $WORMDIR/$op
	log_must worm_try -c true $op $WORMDIR/$op $WORMDIR/other

	worm_mkfile $WORMDIR/$op.worm
	print="$(xxh128digest $WORMDIR/$op.worm)"
	worm_try -c "zfs worm commit -r 1h $WORMDIR/$op.worm" $op \
	    $WORMDIR/$op.worm $WORMDIR/other
	log_must test $? -eq 1
	log_must test "$(worm_state $WORMDIR/$op.worm)" = "retained"
	log_must test "$(xxh128digest $WORMDIR/$op.worm)" = "$print"
done

# Opening it for writing is refused already.
log_must ksh -c ": <$WORMDIR/write.worm"
log_mustnot ksh -c ": <>$WORMDIR/write.worm"

# What was written through a descriptor before the commit is included.
worm_mkfile $WORMDIR/late
log_must dd if=/dev/zero of=$WORMDIR/zero bs=128k count=2
exec 5<>$WORMDIR/late
log_must eval "dd if=$WORMDIR/zero bs=128k count=2 >&5"
log_must zfs worm commit -r 1h $WORMDIR/late
exec 5>&-
log_must cmp $WORMDIR/late $WORMDIR/zero

worm_mkfile $WORMDIR/mapped
log_must worm_try -c "! zfs worm commit -r 1h $WORMDIR/mapped" mapped \
    $WORMDIR/mapped
log_must test "$(worm_state $WORMDIR/mapped)" = "-"
log_must zfs worm commit -r 1h $WORMDIR/mapped

log_pass "Descriptors from before the commit cannot be used for changes"
