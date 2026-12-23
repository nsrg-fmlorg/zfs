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

. $STF_SUITE/include/kstat.shlib
. $STF_SUITE/tests/functional/worm/worm.kshlib

#
# DESCRIPTION:
#	What is refused because of WORM is counted, and there are events.
#
# STRATEGY:
#	1. Try what is not possible, and check the counters
#	2. Check that there is an event that tells the operation and the file,
#	   and that the number of events is limited
#	3. Check that nothing of this is in the log
#

verify_runnable "global"

typeset POOL=${TESTPOOL}refused
typeset FS=$POOL/fs
typeset DIR=/$POOL/fs
typeset EVENTS=$TEST_BASE_DIR/worm_refused.events

function cleanup
{
	worm_pool_destroy $POOL
	rm -f $EVENTS
}

function check # counter command...
{
	typeset stat=$1
	typeset before=$(kstat worm_refused.$stat)

	shift
	log_mustnot "$@"
	log_must test $(kstat worm_refused.$stat) -gt $before
}

log_onexit cleanup
log_assert "What is refused because of WORM is counted"

worm_pool_create $POOL -O mountpoint=/$POOL
worm_create $FS
log_must zfs snapshot $FS@a
worm_mkcommitted $DIR/file 1h
worm_mkfile $DIR/other
typeset -i records=$(zfs worm log $POOL | wc -l)
log_must zpool events -c

check write eval "echo x >>$DIR/file"
check change worm_try chmod $DIR/file
check remove worm_try unlink $DIR/file
check rename worm_try rename $DIR/file $DIR/other2
check rollback zfs rollback $FS@a
log_must zfs snapshot $FS@b
log_must zfs worm lock -r 1h $FS@b
check destroy zfs destroy $FS@b

log_must eval "zpool events -v $POOL >$EVENTS"
log_must grep -q "sysevent.fs.zfs.worm_refused" $EVENTS
log_must grep -q "operation = \"remove\"" $EVENTS
log_must grep -q "object = 0x$(printf %x $(get_objnum $DIR/file))" $EVENTS

# more than there can be events
log_must zpool events -c
typeset -i before=$(kstat worm_refused.remove)
for i in {1..300}; do
	worm_try unlink $DIR/file 2>/dev/null
done
log_must test $(kstat worm_refused.remove) -ge $((before + 300))
log_must test $(zpool events -H $POOL | grep -c worm_refused) -lt 300

# the lock is the only one that is new
log_must test $(zfs worm log $POOL | wc -l) -eq $((records + 1))

log_pass "What is refused because of WORM is counted"
