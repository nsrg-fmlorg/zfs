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

#
# DESCRIPTION:
#	A send stream of a file system with aclmode=keepdeny says so, and is
#	refused by a pool where the property cannot be set to keepdeny.
#
# STRATEGY:
#	1. Send a file system with aclmode=keepdeny, one that inherits it,
#	   and one with aclmode=discard, with and without properties.
#	2. Verify that only the first two are refused by a pool without the
#	   aclmode_keepdeny feature, and leave nothing behind.
#	3. Verify that a pool with the feature receives them with the value,
#	   with and without properties, and that -o and -x go before it.
#	4. Verify that the value is set by an incremental stream too, and that
#	   what a partial receive has saved is sent with it.
#	5. Verify that a user who may receive, but not set aclmode, can receive
#	   it and gets the value.
#	6. Set aclmode back to discard, and verify that the new stream is
#	   received without the feature.
#

verify_runnable "global"

typeset src=aclmode_src
typeset old=aclmode_old
typeset new=aclmode_new
typeset base=$TEST_BASE_DIR/aclmode_send
typeset user=aclmodeusr
typeset group=aclmodegrp

function cleanup
{
	typeset p

	for p in $src $old $new; do
		poolexists $p && destroy_pool $p
	done
	rm -f $base.*
	del_user $user
	del_group $group
}

log_assert "a pool without the feature refuses aclmode=keepdeny"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $base.src $base.old $base.new
log_must zpool create $src $base.src
log_must zpool create -o feature@aclmode_keepdeny=disabled \
    -o feature@acl_limit=disabled $old $base.old
log_must zpool create $new $base.new

log_must zfs create -o aclmode=keepdeny $src/dir
log_must zfs create $src/dir/child
log_must zfs create $src/file
log_must zfs snapshot -r $src@s

log_must eval "zfs send $src/file@s > $base.old.stream"
for fs in dir dir/child file; do
	name=${fs#*/}
	for opt in "" "-p"; do
		log_must eval "zfs send $opt $src/$fs@s > $base.stream"
		if [[ $name == file ]]; then
			log_must eval "zfs receive -u $old/$name < $base.stream"
			log_must destroy_dataset $old/$name -r
		else
			log_mustnot eval \
			    "zfs receive -u $old/$name < $base.stream"
			log_mustnot datasetexists $old/$name
		fi
	done
done

for fs in dir dir/child; do
	for opt in "" "-p" "-w"; do
		log_must eval "zfs send $opt $src/$fs@s |
		    zfs receive -u $new/recv"
		log_must test "$(get_prop aclmode $new/recv)" = "keepdeny"
		log_must destroy_dataset $new/recv -r
	done
done
log_must eval "zfs send $src/dir@s | zfs receive -u -o aclmode=discard $new/o"
log_must test "$(get_prop aclmode $new/o)" = "discard"
log_must eval "zfs send -p $src/dir@s | zfs receive -u -x aclmode $new/x"
log_must test "$(get_prop aclmode $new/x)" = "discard"
log_must eval "zfs send $src/dir@s | zfs receive -u -x aclmode $new/x2"
log_must test "$(get_prop aclmode $new/x2)" = "discard"
log_must eval "zfs send -R $src/dir@s | zfs receive -u $new/all"
log_must test "$(get_prop aclmode $new/all/child)" = "keepdeny"

# The value may be set between two snapshots.
log_must eval "zfs send $src/file@s | zfs receive $new/inc"
log_must test "$(get_prop aclmode $new/inc)" = "discard"
log_must zfs set aclmode=keepdeny $src/file
log_must dd if=/dev/urandom of=/$src/file/data bs=1048576 count=8
log_must zfs snapshot $src/file@t
log_must eval "zfs send -i @s $src/file@t > $base.stream"
log_must eval "head -c 4000000 $base.stream > $base.part"
log_mustnot eval "zfs receive -s -F $new/inc < $base.part"
log_must eval "zfs send --saved $new/inc > $base.saved"
log_must eval "zfs receive -u $old/inc < $base.old.stream"
log_mustnot eval "zfs receive -F $old/inc < $base.saved"
log_must zfs receive -A $new/inc
log_must eval "zfs receive -F $new/inc < $base.stream"
log_must test "$(get_prop aclmode $new/inc)" = "keepdeny"
log_must test "$(get_prop mounted $new/inc)" = "yes"
log_must eval "zfs receive -u $new/incx < $base.old.stream"
log_must eval "zfs receive -u -F -x aclmode $new/incx < $base.stream"
log_must test "$(get_prop aclmode $new/incx)" = "discard"

# The received value can be left and taken up again.
log_must zfs inherit aclmode $new/inc
log_must test "$(get_prop aclmode $new/inc)" = "discard"
log_must zfs inherit -S aclmode $new/inc
log_must test "$(get_prop aclmode $new/inc)" = "keepdeny"

# A partial receive of a new file system.
log_must eval "zfs send $src/file@t > $base.stream"
log_must eval "head -c 4000000 $base.stream > $base.part"
log_mustnot eval "zfs receive -s $new/part < $base.part"
log_must test "$(get_prop aclmode $new/part)" = "keepdeny"
log_must eval "zfs send --saved $new/part > $base.saved"
log_mustnot eval "zfs receive $old/part < $base.saved"
token=$(get_prop receive_resume_token $new/part)
log_must eval "zfs send -t $token | zfs receive -s $new/part"
log_must test "$(get_prop aclmode $new/part)" = "keepdeny"

# The stream asks for the value, not a property that aclmode is allowed for.
log_must add_group $group
log_must add_user $group $user
log_must zfs create $new/deleg
log_must zfs allow $user receive,create,mount $new/deleg
log_mustnot user_run $user zfs set aclmode=keepdeny $new/deleg
log_must eval "zfs send $src/dir@s > $base.stream"
log_must chmod 644 $base.stream
log_must user_run $user eval "zfs receive -u $new/deleg/a < $base.stream"
log_must test "$(get_prop aclmode $new/deleg/a)" = "keepdeny"

log_must zfs set aclmode=discard $src/dir
log_must eval "zfs send $src/dir/child@s | zfs receive -u $old/child"

log_pass "a pool without the feature refuses aclmode=keepdeny"
