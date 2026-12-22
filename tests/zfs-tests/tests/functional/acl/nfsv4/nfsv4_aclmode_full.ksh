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
#	With aclmode=full the mode set by chmod(2), or given at creation,
#	is enforced by an ALLOW and a DENY entry for each of owner@, group@
#	and everyone@ at the head of the ACL, as in
#	draft-ietf-nfsv4-acls-update-06 section 10.7.3.
#
# STRATEGY:
#	1. chmod a file that has an entry for a named user, and check the
#	   first six entries, that the named entry is kept, and that the
#	   mode reads back as set.
#	2. chmod again, and check that the ACL did not grow.
#	3. Check that modes where the owner or the group has less than
#	   those after it read back as set.
#	4. chmod a directory, and check that an inheritable owner@ entry
#	   is kept as inherit-only.
#	5. Check that the owner can delete from that directory.
#	6. Create a file below an inheritable group@ entry with
#	   aclinherit=passthrough, and check that the umask applied.
#

verify_runnable "both"

fs=$TESTPOOL/$TESTFS
top=$TESTDIR/full

function cleanup
{
	rm -rf $top
	log_must zfs inherit aclinherit $fs
	log_must zfs set aclmode=discard $fs
}

function check_mode # <object> <mode> <what>
{
	typeset mode=$(stat -f %Lp $1)

	if [[ $mode != $2 ]]; then
		getfacl $1
		log_fail "$3: mode is $mode, expected $2"
	fi
}

function check_entry # <object> <position> <entry> <what>
{
	typeset entry=$(getfacl -q $1 | tr -d ' ' | sed -n "$2p")

	if [[ $entry != $3 ]]; then
		getfacl $1
		log_fail "$4: entry $2 is $entry, expected $3"
	fi
}

log_assert "aclmode=full puts the entries made from the mode first"
log_onexit cleanup

log_must zfs set aclmode=full $fs
log_must mkdir $top

file=$top/file
log_must touch $file
log_must setfacl -a 0 user:2999:rwxp:allow $file
log_must chmod 640 $file
check_mode $file 640 "chmod 640"
check_entry $file 1 "owner@:rw-p--aARWcCos:-------:allow" "chmod 640"
check_entry $file 2 "owner@:--x-----------:-------:deny" "chmod 640"
check_entry $file 3 "group@:r-----a-R-c--s:-------:allow" "chmod 640"
check_entry $file 4 "group@:-wxp----------:-------:deny" "chmod 640"
check_entry $file 5 "everyone@:------a-R-c--s:-------:allow" "chmod 640"
check_entry $file 6 "everyone@:rwxp----------:-------:deny" "chmod 640"
check_entry $file 7 "user:2999:rwxp----------:-------:allow" "chmod 640"

log_must chmod 640 $file
count=$(getfacl -q $file | wc -l)
[[ $count -eq 7 ]] || log_fail "second chmod: $count entries, expected 7"

for mode in 0 7 70 470 47 123 421 777; do
	log_must chmod $mode $file
	check_mode $file $mode "chmod $mode"
done
count=$(getfacl -q $file | wc -l)
[[ $count -eq 4 ]] || log_fail "chmod 777: $count entries, expected 4"

dir=$top/dir
log_must mkdir $dir
log_must setfacl -a 0 owner@:rwxpD:fd:allow $dir
log_must chmod 750 $dir
check_mode $dir 750 "directory"
check_entry $dir 3 "group@:-w-pD---------:-------:deny" "directory"
check_entry $dir 5 "everyone@:rwxpD---------:-------:deny" "directory"
check_entry $dir 6 "owner@:rwxpD---------:fdi----:allow" "directory"

# The deny of everyone@ must not keep the owner from deleting.
log_must chown $ZFS_ACL_STAFF1 $dir
log_must chmod 755 $top $dir
log_must touch $dir/victim
log_must user_run $ZFS_ACL_STAFF1 rm -f $dir/victim
log_mustnot test -e $dir/victim

log_must zfs set aclinherit=passthrough $fs
log_must setfacl -a 0 group@:rwxp:fd:allow $dir
log_must eval "(umask 077; touch $dir/file; mkdir $dir/dir)"
check_mode $dir/file 600 "file created under umask 077"
check_mode $dir/dir 700 "directory created under umask 077"
check_entry $dir/file 4 "group@:rwxp----------:-------:deny" \
    "file created under umask 077"

log_pass "aclmode=full puts the entries made from the mode first"
