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
#	With aclmode=keepdeny chmod(2) replaces the ACL by the one the mode
#	gives, but keeps entries that deny access to named users and groups,
#	and what a directory passes on.
#
# STRATEGY:
#	1. chmod a file that has entries for named users, and check the ACL
#	   and that the mode reads back as set.
#	2. Check that modes where the owner or the group has less than
#	   those after it read back as set.
#	3. Check that a deny entry of a group still holds for the owner of the
#	   file, and that one of the owner does not keep the mode from being
#	   set.
#	4. Set the ACL of such a file with the deny entries first, and check
#	   that it is stored that way and that chmod puts it right.
#	5. chmod a file that has deny entries for its owner and its group, and
#	   check that they do not count until it belongs to somebody else.
#	6. chmod a directory twice, and check that inheritable entries are
#	   kept as inherit-only and other entries are gone.
#	7. Create a file and a directory in it, and check that they inherit
#	   the entry of the named user, and get the same ACL as with
#	   aclmode=discard.
#	8. Check who may delete in a directory that has an entry which denies
#	   delete_child to its group, also with the sticky bit.
#	9. Change the group after aclmode is no longer keepdeny, and check
#	   that the ACL stays as it is, and that chmod with aclmode=keepdeny
#	   puts the deny entry first.
#	10. Give a directory as many inheritable entries as can be set, and
#	   check that the ACL can still be read after each change.
#

verify_runnable "both"

fs=$TESTPOOL/$TESTFS
top=$TESTDIR/keepdeny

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

function check_count # <object> <entries> <what>
{
	typeset count=$(getfacl -q $1 | wc -l)

	if [[ $count -ne $2 ]]; then
		getfacl $1
		log_fail "$3: $count entries, expected $2"
	fi
}

log_assert "aclmode=keepdeny keeps deny entries and what a directory passes on"
log_onexit cleanup

log_must zfs set aclmode=keepdeny $fs
log_must mkdir $top

file=$top/file
log_must touch $file
log_must setfacl -a 0 user:2998:rwxpC:allow,user:2999:r:deny $file
log_must chmod 640 $file
check_mode $file 640 "chmod 640"
check_entry $file 1 "user:2999:r-------------:-------:deny" "chmod 640"
check_entry $file 2 "owner@:rw-p--aARWcCos:-------:allow" "chmod 640"
check_entry $file 3 "group@:r-----a-R-c--s:-------:allow" "chmod 640"
check_entry $file 4 "everyone@:------a-R-c--s:-------:allow" "chmod 640"
check_count $file 4 "chmod 640"

for mode in 0 7 70 470 47 123 421 777; do
	log_must chmod $mode $file
	check_mode $file $mode "chmod $mode"
done
check_count $file 4 "chmod 777"

log_must chmod 755 $top
log_must chown $ZFS_ACL_STAFF1:0 $file
log_must setfacl -a 0 user:$ZFS_ACL_STAFF1:r:deny $file
log_must chmod 604 $file
check_mode $file 604 "owner denied"
log_must user_run $ZFS_ACL_STAFF1 cat $file
log_must setfacl -a 0 group:$ZFS_ACL_STAFF_GROUP:r:deny $file
log_must chmod 604 $file
check_mode $file 604 "group of the owner denied"
log_mustnot user_run $ZFS_ACL_STAFF1 cat $file

# An ACL is stored in the order it has, and the next chmod sets the mode.
log_must rm $file
log_must touch $file
log_must chown $ZFS_ACL_STAFF1:$ZFS_ACL_STAFF_GROUP $file
log_must chmod 604 $file
log_must user_run $ZFS_ACL_STAFF1 cat $file
acl=$(getfacl -q $file | tr -d ' ')
count=$(echo "$acl" | wc -l)
sorted=$(echo "$acl" | grep :deny; echo "$acl" | grep :allow)
[[ "$acl" != "$sorted" ]] || log_fail "chmod 604: no allow entry before a deny"
remove=""
for ((n = 0; n < count; n++)); do
	remove="$remove -x $count"
done
log_must setfacl -a 0 $(echo $sorted | tr ' ' ,) $remove $file
[[ "$(getfacl -q $file | tr -d ' ')" == "$sorted" ]] ||
    log_fail "the ACL is not stored as it was set"
log_mustnot user_run $ZFS_ACL_STAFF1 cat $file
log_must chmod 604 $file
[[ "$(getfacl -q $file | tr -d ' ')" == "$acl" ]] ||
    log_fail "chmod 604: the ACL is not what it was"
log_must user_run $ZFS_ACL_STAFF1 cat $file

# Entries that name the owner and the group wait until these are others.
log_must rm $file
log_must touch $file
log_must chown $ZFS_ACL_STAFF1:$ZFS_ACL_STAFF_GROUP $file
log_must setfacl -a 0 user:$ZFS_ACL_STAFF1:r:deny $file
log_must setfacl -a 0 group:$ZFS_ACL_STAFF_GROUP:r:deny $file
for mode in 0 7 70 77 470 47 604 123 421 777 644; do
	log_must chmod $mode $file
	check_mode $file $mode "owner and group denied"
	acl=$(getfacl -q $file)
	log_must chmod $mode $file
	[[ "$(getfacl -q $file)" == "$acl" ]] ||
	    log_fail "chmod $mode: the second one changes the ACL"
done
check_count $file 5 "owner and group denied"
log_must user_run $ZFS_ACL_STAFF1 cat $file
log_must chown 0 $file
log_mustnot user_run $ZFS_ACL_STAFF1 cat $file
log_must chmod 644 $file
log_mustnot user_run $ZFS_ACL_STAFF1 cat $file
log_must setfacl -x 0 $file
log_must user_run $ZFS_ACL_STAFF1 cat $file
log_must chgrp 0 $file
check_mode $file 644 "chgrp"
log_mustnot user_run $ZFS_ACL_STAFF1 cat $file
log_must chmod 644 $file
log_mustnot user_run $ZFS_ACL_STAFF1 cat $file

dir=$top/dir
log_must mkdir $dir
log_must setfacl -a 0 owner@:rwxpD:fd:allow,user:2999:rwxp:fd:allow $dir
log_must setfacl -a 2 user:2998:w:fdn:deny,user:2998:rwxp::allow $dir
for i in 1 2; do
	log_must chmod 750 $dir
	check_mode $dir 750 "directory"
	check_entry $dir 1 "owner@:rwxpD---------:fdi----:allow" "directory"
	check_entry $dir 2 "user:2999:rwxp----------:fdi----:allow" "directory"
	check_entry $dir 3 "user:2998:-w------------:fd-n---:deny" "directory"
	check_count $dir 6 "directory"
done
log_must setfacl -a 0 group:$ZFS_ACL_STAFF_GROUP:r:deny $dir
log_must chgrp $ZFS_ACL_STAFF_GROUP $dir
log_must chmod 750 $dir
log_must chgrp 0 $dir
check_mode $dir 750 "directory chgrp"

# A deny entry that is inherited as well is not added again by each chgrp.
log_must mkdir $top/move
log_must chgrp $ZFS_ACL_STAFF_GROUP $top/move
log_must chmod 770 $top/move
log_must setfacl -a 2 group:$ZFS_ACL_STAFF_GROUP:w:fd:deny $top/move
for i in 1 2 3; do
	log_must chgrp 0 $top/move
	check_count $top/move 5 "chgrp $i"
	log_must chgrp $ZFS_ACL_STAFF_GROUP $top/move
done

# What denies delete_child to the group does not count until it is another.
log_must mkdir $top/del
log_must chgrp $ZFS_ACL_STAFF_GROUP $top/del
log_must setfacl -a 0 group:$ZFS_ACL_STAFF_GROUP:D:deny $top/del
log_must chmod 770 $top/del
log_must touch $top/del/a $top/del/b
log_must user_run $ZFS_ACL_STAFF1 rm -f $top/del/a
log_must chmod 1770 $top/del
log_mustnot user_run $ZFS_ACL_STAFF1 rm -f $top/del/b
log_must user_run $ZFS_ACL_STAFF1 touch $top/del/c
log_mustnot user_run $ZFS_ACL_STAFF1 rm -f $top/del/c
log_must chmod 777 $top/del
log_must user_run $ZFS_ACL_STAFF1 rm -f $top/del/b
log_must chgrp 0 $top/del
log_mustnot user_run $ZFS_ACL_STAFF1 rm -f $top/del/c

# With another aclmode chgrp leaves the ACL alone.
log_must rm $file
log_must touch $file
log_must chgrp $ZFS_ACL_STAFF_GROUP $file
log_must setfacl -a 0 group:$ZFS_ACL_STAFF_GROUP:r:deny $file
log_must chmod 640 $file
acl=$(getfacl -q $file)
log_must zfs set aclmode=passthrough $fs
log_must chgrp 0 $file
[[ "$(getfacl -q $file)" == "$acl" ]] ||
    log_fail "chgrp with aclmode=passthrough changes the ACL"
log_must zfs set aclmode=keepdeny $fs
log_must chmod 640 $file
check_entry $file 1 "group:$ZFS_ACL_STAFF_GROUP:r-------------:-------:deny" \
    "chmod after aclmode was not keepdeny"

# 124 entries is what setfacl(1) can set, so that chmod(2) has room to split
# them, and 254 is what getfacl(1) can read.
log_must mkdir $top/many
log_must chown $ZFS_ACL_STAFF1:$ZFS_ACL_STAFF_GROUP $top/many
many=user:$ZFS_ACL_STAFF1:w:fd:deny
for ((n = 1; n < 121; n++)); do
	((n % 2)) && many=$many,group:$ZFS_ACL_STAFF_GROUP:w:fd:deny ||
	    many=$many,user:$ZFS_ACL_STAFF1:w:fd:deny
done
log_must setfacl -a 0 $many $top/many
check_count $top/many 124 "124 entries"
log_mustnot setfacl -a 0 user:$ZFS_ACL_STAFF1:w:fd:deny $top/many
for who in 0:0 $ZFS_ACL_STAFF1:$ZFS_ACL_STAFF_GROUP; do
	for mode in 770 604 755; do
		log_must chmod $mode $top/many
		check_mode $top/many $mode "many entries"
	done
	log_must mkdir $top/many/$mode-${who%%:*}
	log_must chmod 604 $top/many/$mode-${who%%:*}
	check_mode $top/many/$mode-${who%%:*} 604 "many inherited entries"
	log_must chown $who $top/many
	log_must getfacl -q $top/many
done

log_must mkdir $dir/dir1
log_must touch $dir/file1
log_must zfs set aclmode=discard $fs
log_must mkdir $dir/dir2
log_must touch $dir/file2
for type in dir file; do
	getfacl -q $dir/${type}1 | grep -q "user:2999:rw" ||
	    log_fail "$type does not inherit the entry of the named user"
	[[ "$(getfacl -q $dir/${type}1)" == "$(getfacl -q $dir/${type}2)" ]] ||
	    log_fail "$type: aclmode changes the ACL at creation"
done

log_pass "aclmode=keepdeny keeps deny entries and what a directory passes on"
