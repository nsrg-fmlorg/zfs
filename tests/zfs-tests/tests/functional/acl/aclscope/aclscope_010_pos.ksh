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
# Copyright (c) 2026 by Showta Ishizaki
#

. $STF_SUITE/tests/functional/acl/aclscope/aclscope.kshlib

#
# DESCRIPTION:
#	Under aclscope=directory a lock takes the rights AFS asks for one
#	(HandleLocking() in OpenAFS's src/viced/afsfileprocs.c): a read
#	lock the lock right k or the write right, a write lock the write
#	right, and the owner of a file either with the insert right on its
#	directory.  With aclscope=file a lock takes what it did before.
#
# STRATEGY:
#	1. Give staff1, the owner of a file, insert on the directory and
#	   only read of the files, and staff2 only read of the files.
#	   Verify staff1 takes a read lock and staff2 does not, with
#	   fcntl(2) and with flock(2).
#	2. Give staff2 k as well, and verify it takes a read lock.
#	3. Give staff2 write instead, and verify it takes both locks.
#	4. Give nobody anything, and verify root takes both locks.
#	5. With aclscope=file, verify staff2 with only read takes a read
#	   lock on a new file, as before.
#

verify_runnable "both"

log_assert "aclscope=directory: locks take the rights AFS asks for"
log_onexit aclscope_cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW
log_must user_run $ZFS_ACL_STAFF1 "echo hello > $f"
log_must user_run $ZFS_ACL_STAFF1 chmod 0600 $f

aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILER $ZFS_ACL_STAFF2 x $FILER
for how in fcntl flock; do
	aclscope_lock_is 0 $ZFS_ACL_STAFF1 r $how $f
	aclscope_lock_is 1 $ZFS_ACL_STAFF2 r $how $f
done

aclscope_add_afs $d $ZFS_ACL_STAFF2 "$FILER+k" fdi
for how in fcntl flock; do
	aclscope_lock_is 0 $ZFS_ACL_STAFF2 r $how $f
done

aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILER $ZFS_ACL_STAFF2 x $FILERW
for how in fcntl flock; do
	aclscope_lock_is 0 $ZFS_ACL_STAFF2 r $how $f
	aclscope_lock_is 0 $ZFS_ACL_STAFF2 w $how $f
done

aclscope_dir $d
for how in fcntl flock; do
	aclscope_lock_is 0 root r $how $f
	aclscope_lock_is 0 root w $how $f
done

log_must zfs inherit aclscope $TESTPOOL/$TESTFS
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW $ZFS_ACL_STAFF2 x $FILER
log_must user_run $ZFS_ACL_STAFF1 "echo hello > $d/g"
for how in fcntl flock; do
	aclscope_lock_is 0 $ZFS_ACL_STAFF2 r $how $d/g
done

log_pass "aclscope=directory: locks take the rights AFS asks for"
