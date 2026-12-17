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
#	Under aclscope=directory an ACL keeps the AFS rights k and A to H:
#	they are stored, inherited and shown.  With aclscope=file they are
#	refused, as before they had a name.
#
# STRATEGY:
#	1. Put A to H on a directory entry and k with A, C, E and G on an
#	   inheritable one, and verify the directory's ACL shows them.
#	2. Verify a new subdirectory inherits the inheritable one, and a
#	   file is shown with it, as the ACL that decides for the file.
#	3. Verify they are still there after a remount.
#	4. With aclscope=file, verify an entry with an AFS right is
#	   refused and the stored ones stay.
#

verify_runnable "both"

log_assert "aclscope=directory: the AFS rights are kept and shown"
log_onexit aclscope_cleanup

DIRAFS="+-ABCDEFGH"
FILEAFS="+kA-C-E-G-"

function has_afs
{
	aclscope_showacl $1 > $TEST_BASE_DIR/acl.$$
	cat $TEST_BASE_DIR/acl.$$
	grep -qF -- "$2" $TEST_BASE_DIR/acl.$$ || log_fail "$1 lacks $2"
	rm -f $TEST_BASE_DIR/acl.$$
}

aclscope_on
d=$TESTDIR/d
log_must mkdir $d
aclscope_dir $d $ZFS_ACL_STAFF1 $DIRRW $FILERW
aclscope_add_afs $d $ZFS_ACL_STAFF2 "x+ABCDEFGH" d
aclscope_add_afs $d $ZFS_ACL_STAFF2 "$FILER+kACEG" fdi
has_afs $d $DIRAFS
has_afs $d $FILEAFS

log_must user_run $ZFS_ACL_STAFF1 mkdir $d/sub
log_must user_run $ZFS_ACL_STAFF1 "echo hello > $d/f"
has_afs $d/sub $FILEAFS
has_afs $d/f $FILEAFS

log_must zfs umount $TESTPOOL/$TESTFS
log_must zfs mount $TESTPOOL/$TESTFS
has_afs $d $DIRAFS
has_afs $d $FILEAFS
has_afs $d/sub $FILEAFS

log_must zfs inherit aclscope $TESTPOOL/$TESTFS
log_mustnot eval "$(aclscope_afscmd $d $ZFS_ACL_STAFF2 "x+k" d)"
has_afs $d $DIRAFS

log_pass "aclscope=directory: the AFS rights are kept and shown"
