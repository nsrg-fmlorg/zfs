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
# Copyright (c) 2026 by Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/acl/acl_common.kshlib

#
# DESCRIPTION:
#	The mode computed from an NFSv4 ACL takes the owner and group bits
#	from owner@ and group@ only (RFC 8881 6.3.2).  An entry naming the
#	user or group that owns the file does not count as owner@ or group@.
#
# STRATEGY:
#	1. Allow read_data, write_data and append_data to the owning user
#	   by name, ahead of a trivial ACL for mode 0400.
#	2. Do the same for the owning group.
#

verify_runnable "both"

function cleanup
{
	rm -f $file
}

function check_mode # <file> <mode> <what>
{
	typeset mode=$(stat -f %Lp $1)

	if [[ $mode != $2 ]]; then
		getfacl $1
		log_fail "$3: mode is $mode, expected $2"
	fi
	log_note "$3: mode $mode"
}

log_assert "Entries naming the owner do not count as owner@ or group@"
log_onexit cleanup

file=$TESTDIR/file
log_must touch $file
log_must chown 0:0 $file

log_must chmod 400 $file
log_must setfacl -a 0 user:0:read_data/write_data/append_data::allow $file
check_mode $file 400 "the owning user named"

log_must chmod 400 $file
log_must setfacl -a 0 group:0:read_data/write_data/append_data::allow $file
check_mode $file 400 "the owning group named"

log_pass "Entries naming the owner do not count as owner@ or group@"
