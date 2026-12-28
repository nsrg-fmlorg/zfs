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
#	The acl_limit feature is active once the mode limits an ACL, and a
#	pool without it does not receive the file system.
#
# STRATEGY:
#	1. Verify that aclmode=full is refused without the feature.
#	2. Verify that the feature is active after a chmod of a file with an
#	   ACL, and not before.
#	3. Send the file system to a pool without the feature, and verify that
#	   it is refused.
#	4. Send it to a pool with the feature, also raw and incrementally, and
#	   verify that the ACL is limited there and comes back with chmod.
#	5. Destroy the file systems, and verify that the feature is not active.
#

verify_runnable "global"

typeset src=acllimit_src
typeset old=acllimit_old
typeset new=acllimit_new
typeset base=$TEST_BASE_DIR/acllimit
u=$ZFS_ACL_STAFF1

function cleanup
{
	typeset p

	for p in $src $old $new; do
		poolexists $p && destroy_pool $p
	done
	rm -f $base.*
}

function check_feature # <pool> <state>
{
	typeset state

	log_must zpool sync $1
	state=$(get_pool_prop feature@acl_limit $1)
	[[ $state == $2 ]] || log_fail "$1: acl_limit is $state, expected $2"
}

log_assert "acl_limit is active once the mode limits an ACL"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $base.src $base.old $base.new
log_must zpool create $src $base.src
log_must zpool create -o feature@acl_limit=disabled $old $base.old
log_must zpool create $new $base.new
log_must chmod 755 /$src /$new

log_mustnot zfs create -o aclmode=full $old/a
log_must zfs create -o aclmode=full $src/a
check_feature $src enabled
log_must touch /$src/a/f
log_must chmod 600 /$src/a/f
check_feature $src enabled
log_must zfs snapshot $src/a@0
log_must setfacl -a 0 user:$u:rw:allow /$src/a/f
check_feature $src enabled
log_must chmod 600 /$src/a/f
check_feature $src active
log_must zfs snapshot $src/a@1

log_must eval "zfs send $src/a@0 | zfs receive $old/a"
log_mustnot eval "zfs send -i @0 $src/a@1 | zfs receive -F $old/a"
log_mustnot eval "zfs send $src/a@1 | zfs receive $old/b"

log_must eval "zfs send $src/a@0 | zfs receive $new/inc"
check_feature $new enabled
log_must eval "zfs send -i @0 $src/a@1 | zfs receive -F $new/inc"
check_feature $new active
log_must eval "zfs send $src/a@1 | zfs receive $new/plain"
log_must eval "zfs send -w $src/a@1 | zfs receive $new/raw"
log_must eval "zfs send -p $src/a@1 | zfs receive $new/props"
[[ $(get_prop aclmode $new/plain) == keepdeny ]] ||
    log_fail "the stream does not say that DENY entries are to be kept"
[[ $(get_prop aclmode $new/props) == full ]] ||
    log_fail "aclmode of the stream is not set"
for f in inc plain raw props; do
	log_mustnot user_run $u cat /$new/$f/f
	log_must zfs set aclmode=full $new/$f
	log_must chmod 640 /$new/$f/f
	log_must user_run $u cat /$new/$f/f
	log_mustnot user_run $u eval "echo a >> /$new/$f/f"
done

for f in inc plain raw props; do
	log_must zfs destroy -r $new/$f
done
check_feature $new enabled
log_must zfs destroy -r $src/a
check_feature $src enabled

log_pass "acl_limit is active once the mode limits an ACL"
