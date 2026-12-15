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
#	Under aclscope=directory the mode and the user flags of a directory
#	are changed by whoever holds delete_child, add_file or
#	add_subdirectory on its own ACL, as AFS lets the holder of delete or
#	insert store a directory's status, and not by write_attributes.
#

verify_runnable "both"

log_assert "aclscope=directory: a directory's status needs delete or insert"
log_onexit aclscope_cleanup

function dirace
{
	log_must chmod 0700 $d
	log_must setfacl -b $d
	log_must setfacl -a 0 user:$ZFS_ACL_STAFF1:$1::allow $d
}

aclscope_on
d=$TESTDIR/d2
log_must mkdir $d
dirace aAs
log_mustnot user_run $ZFS_ACL_STAFF1 chmod 0750 $d
log_mustnot user_run $ZFS_ACL_STAFF1 chflags nodump $d
dirace aDs
log_must user_run $ZFS_ACL_STAFF1 chmod 0750 $d
log_must user_run $ZFS_ACL_STAFF1 chflags nodump $d
log_must chflags dump $d
dirace aws
log_must user_run $ZFS_ACL_STAFF1 chmod 0755 $d
log_must user_run $ZFS_ACL_STAFF1 chflags nodump $d
dirace as
log_mustnot user_run $ZFS_ACL_STAFF1 chmod 0700 $d
log_must chmod 0700 $d

log_pass "aclscope=directory: a directory's status needs delete or insert"
