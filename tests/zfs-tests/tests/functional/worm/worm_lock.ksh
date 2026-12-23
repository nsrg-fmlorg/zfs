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
#	A locked snapshot cannot be destroyed until the lock has expired.
#
# STRATEGY:
#	1. Lock snapshots of a file system without WORM, and of a volume
#	2. Check that nothing destroys them, also after an export, and that
#	   the lock can be extended but not shortened
#	3. Check that locking several snapshots is all or nothing
#	4. Check that a received stream cannot replace them
#	5. Check that a checkpoint from before the lock cannot be rewound to
#	6. Wait for a lock to expire and destroy the snapshot
#	7. Check the references to the feature, and the log
#

verify_runnable "global"

typeset POOL=${TESTPOOL}lock
typeset FS=$POOL/fs
typeset STREAM=$TEST_BASE_DIR/worm_lock.stream

function cleanup
{
	worm_pool_destroy $POOL
	rm -f $STREAM
}

function lock_left # snapshot
{
	zfs get -Hpo value wormlock $1
}

function lock_refcount
{
	zpool get -Hpo value feature@worm $POOL
}

log_onexit cleanup
log_assert "Locked snapshots cannot be destroyed until the lock has expired"

worm_pool_create $POOL -O mountpoint=/$POOL
log_must zfs create $FS
log_must zfs create -V 16m $POOL/vol
log_must dd if=/dev/urandom of=/$POOL/fs/file bs=128k count=2
log_must zfs snapshot $FS@a
log_must zfs snapshot $FS@b
log_must zfs snapshot $FS@c
log_must zfs snapshot $POOL/vol@a
log_must test "$(lock_refcount)" = "enabled"

# arguments
log_mustnot zfs worm lock $FS@b
log_mustnot zfs worm lock -r 0 $FS@b
log_mustnot zfs worm lock -r 101y $FS@b
log_mustnot zfs worm lock -r 1h $FS
log_mustnot zfs worm lock -r 1h $FS@b $FS@nosuch
log_must test "$(lock_left $FS@b)" = "-"
if is_linux; then
	log_mustnot user_run nobody zfs worm lock -r 1h $FS@b
fi

log_must zpool checkpoint $POOL
log_must zfs worm lock -r 1h $FS@b $POOL/vol@a
log_must test "$(lock_refcount)" = "active"
log_must test $(lock_left $FS@b) -gt 3000
log_must test $(lock_left $FS@b) -le 3600
log_must test "$(lock_left $FS@a)" = "-"
log_mustnot zfs worm lock -r 10 $FS@b
log_must zfs worm lock -r 2h $FS@b
log_must test $(lock_left $FS@b) -gt 3600

function check_locked
{
	log_mustnot zfs destroy $FS@b
	log_mustnot zfs destroy -d $FS@b
	log_mustnot zfs destroy $FS@a%c
	log_mustnot zfs destroy -r $FS
	log_mustnot zfs destroy $POOL/vol@a
	log_mustnot zfs destroy -r $POOL/vol
	log_mustnot zfs program $POOL - $FS@b <<-EOF
		args = ...
		if zfs.sync.destroy(args["argv"][1]) ~= 0 then
			error("refused")
		end
	EOF
	log_must snapexists $FS@a
	log_must snapexists $FS@b
	log_must snapexists $FS@c
	log_must snapexists $POOL/vol@a
}

check_locked
log_must zpool export $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
check_locked

# A promoted clone takes the snapshot along, and the lock with it.
log_must zfs clone $FS@b $POOL/clone
log_must zfs promote $POOL/clone
log_must test $(lock_left $POOL/clone@b) -gt 3600
log_mustnot zfs destroy $POOL/clone@b
log_must zfs promote $FS
log_must zfs destroy $POOL/clone

# Receiving would have to destroy what is newer than the base.
log_must eval "zfs send $FS@a >$STREAM"
log_must eval "zfs receive $POOL/recv <$STREAM"
log_must zfs snapshot $POOL/recv@newer
log_must zfs worm lock -r forever $POOL/recv@newer
log_must test "$(lock_left $POOL/recv@newer)" = "forever"
log_must eval "zfs send -i @a $FS@c >$STREAM"
log_mustnot eval "zfs receive -F $POOL/recv <$STREAM"
log_must snapexists $POOL/recv@newer

# a checkpoint from before the locks
log_must zpool export $POOL
log_mustnot zpool import -d $TEST_BASE_DIR --rewind-to-checkpoint $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
log_must zpool checkpoint -d $POOL
check_locked

# This may destroy what is not locked, but not go any further back.
log_mustnot zfs rollback -r $FS@a
log_must snapexists $FS@b

# expiry
log_must zfs worm lock -r 2 $FS@a
log_mustnot zfs destroy $FS@a
typeset i
for i in {1..60}; do
	[[ $(lock_left $FS@a) == "-" ]] && break
	sleep 1
done
log_must zfs destroy $FS@a
log_mustnot snapexists $FS@a

log_must zpool sync $POOL
log_must eval "zdb -d $POOL | grep 'Verified worm feature refcount'"
log_must zfs worm log -c $POOL
log_must test $(worm_log_count $POOL lock $FS@b) -eq 2
log_must test $(worm_log_count $POOL lock $FS@a) -eq 1
log_must test $(worm_log_count $POOL destroy $FS@a) -eq 1
log_must test $(worm_log_count $POOL destroy $FS@b) -eq 0

log_pass "Locked snapshots cannot be destroyed until the lock has expired"
