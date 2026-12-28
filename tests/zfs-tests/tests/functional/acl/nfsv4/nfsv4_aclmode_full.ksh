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
#	With aclmode=full chmod(2) leaves the ACL as it was set, and the mode
#	limits what it allows.
#
# STRATEGY:
#	1. chmod a file that has entries for named users, and check the mode,
#	   the ACL that is shown and who has access.
#	2. Raise the mode again, and check that the entries are back.
#	3. Check that a named group does not give the owner more than the mode.
#	4. Give the file to a named user and to a named group and back, and
#	   check who has access.
#	5. Check that a directory passes on what it did before the chmod.
#	6. Set the project ID of a limited file, and check that the ACL that is
#	   stored did not change.
#	7. Remount the file system, and check that the limit is still there.
#	8. Set the ACL that is shown, and check that access stays the same.
#	9. Drop the setuid bit, and check that this sets no limit and does not
#	   remove one.
#	10. chmod with aclmode=discard, and check that the ACL is gone.
#

verify_runnable "both"

fs=$TESTPOOL/$TESTFS
top=$TESTDIR/full
u=$ZFS_ACL_STAFF1
g=$ZFS_ACL_STAFF_GROUP

function cleanup
{
	rm -rf $top
	log_must zfs set aclmode=discard $fs
}

function check_mode # <object> <mode>
{
	typeset mode=$(stat -f %Lp $1)

	[[ $mode == $2 ]] || log_fail "$1: mode is $mode, expected $2"
}

function check_acl # <object> <entry>...
{
	typeset obj=$1 want
	typeset acl=$(getfacl -q $obj | tr -d ' ')

	shift
	want=$(printf '%s\n' "$@")
	if [[ $acl != $want ]]; then
		getfacl $obj
		log_fail "$obj: expected $want"
	fi
}

log_assert "with aclmode=full the mode limits the ACL and does not change it"
log_onexit cleanup

log_must zfs set aclmode=full $fs
log_must mkdir $top
log_must chmod 755 $top

file=$top/file
log_must touch $file
log_must chmod 644 $file
log_must setfacl -a 0 user:2999:r:deny,user:$u:rwC:allow $file
log_must user_run $u eval "echo a >> $file"

log_must chmod 600 $file
check_mode $file 600
check_acl $file "user:2999:r-------------:-------:deny" \
    "owner@:rw-p--aARWcCos:-------:allow" \
    "group@:------a-R-c--s:-------:allow" \
    "everyone@:------a-R-c--s:-------:allow"
log_mustnot user_run $u cat $file

log_must chmod 640 $file
log_must user_run $u cat $file
log_mustnot user_run $u eval "echo a >> $file"

log_must chmod 460 $file
check_mode $file 460
check_acl $file "owner@:-w-p----------:-------:deny" \
    "user:2999:r-------------:-------:deny" \
    "user:$u:rw------------:-------:allow" \
    "owner@:r-----aARWcCos:-------:allow" \
    "group@:rw-p--a-R-c--s:-------:allow" \
    "everyone@:------a-R-c--s:-------:allow"
log_must user_run $u eval "echo a >> $file"

for mode in 0 7 70 470 47 123 421 777; do
	log_must chmod $mode $file
	check_mode $file $mode
done

# The owner is a member of a group that has an entry.
log_must touch $top/own
log_must chown $u:0 $top/own
log_must setfacl -a 0 group:$g:rw:allow $top/own
log_must chmod 460 $top/own
log_must user_run $u cat $top/own
log_mustnot user_run $u eval "echo a >> $top/own"
log_must chown 0 $top/own
log_must user_run $u eval "echo a >> $top/own"
log_must chmod 640 $top/own
log_must chgrp $g $top/own
log_mustnot user_run $u eval "echo a >> $top/own"
log_must chmod 604 $top/own
log_mustnot user_run $u cat $top/own
log_must chgrp 0 $top/own
log_must user_run $u cat $top/own

dir=$top/dir
log_must mkdir $dir
log_must setfacl -a 0 user:$u:rwxp:fd:allow $dir
log_must touch $dir/before
log_must chmod 700 $dir
log_mustnot user_run $u ls $dir
log_must touch $dir/after
[[ "$(getfacl -q $dir/before)" == "$(getfacl -q $dir/after)" ]] ||
    log_fail "chmod changes what the directory passes on"
log_must chmod 770 $dir
log_must user_run $u touch $dir/new

log_must chmod 600 $file
log_must zfs project -p 7 $file
log_mustnot user_run $u cat $file
log_must zfs unmount $fs
log_must zfs mount $fs
check_mode $file 600
log_mustnot user_run $u cat $file
log_must chmod 660 $file
log_must user_run $u eval "echo a >> $file"

log_must chmod 640 $file
acl=$(getfacl -q $file)
log_must setfacl -a 0 user:2998:r:deny $file
log_must setfacl -x 0 $file
[[ "$(getfacl -q $file)" == "$acl" ]] || log_fail "setfacl changes the ACL"
check_mode $file 640
log_must user_run $u cat $file
log_mustnot user_run $u eval "echo a >> $file"

log_must touch $top/setid
log_must chmod 4755 $top/setid
log_must setfacl -a 0 user:$u:rwxp:allow $top/setid
log_must chmod 755 $top/setid
log_must user_run $u eval "echo a >> $top/setid"
log_must chmod 4711 $top/setid
log_must chmod 711 $top/setid
log_mustnot user_run $u eval "echo a >> $top/setid"

log_must zfs set aclmode=discard $fs
log_must chmod 660 $file
log_mustnot user_run $u cat $file

log_pass "with aclmode=full the mode limits the ACL and does not change it"
