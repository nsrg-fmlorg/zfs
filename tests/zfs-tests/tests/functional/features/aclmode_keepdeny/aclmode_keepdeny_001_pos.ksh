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
#	The aclmode_keepdeny feature is active as long as a file system has
#	aclmode=keepdeny.
#
# STRATEGY:
#	1. Verify that aclmode=keepdeny is refused without the feature.
#	2. Set it on file systems, change it, inherit it and destroy them, and
#	   verify that the feature is active until the last one is gone.
#	3. Do the same with a received value, alone and below a local one.
#	4. Verify that the state is the same after export and import.
#

verify_runnable "global"

typeset pool=aclmode_keepdeny
typeset base=$TEST_BASE_DIR/aclmode_keepdeny

function cleanup
{
	poolexists $pool && destroy_pool $pool
	rm -f $base.*
}

function check_state # <state> <what>
{
	typeset state=$(get_pool_prop feature@aclmode_keepdeny $pool)

	[[ $state == $1 ]] || log_fail "$2: the feature is $state, not $1"
}

log_assert "the feature is active while aclmode=keepdeny is in use"
log_onexit cleanup

log_must truncate -s $MINVDEVSIZE $base.vdev
# acl_limit would enable it as well.
log_must zpool create -o feature@aclmode_keepdeny=disabled \
    -o feature@acl_limit=disabled $pool $base.vdev
log_must zfs create $pool/a
log_mustnot zfs set aclmode=keepdeny $pool/a
log_mustnot zfs create -o aclmode=keepdeny $pool/b
log_mustnot datasetexists $pool/b
log_must test "$(get_prop aclmode $pool/a)" = "discard"
check_state disabled "refused"

log_must zpool set feature@aclmode_keepdeny=enabled $pool
check_state enabled "zpool set"
log_must zfs set aclmode=passthrough $pool/a
check_state enabled "another value"

log_must zfs set aclmode=keepdeny $pool/a
check_state active "zfs set"
log_must zfs set aclmode=keepdeny $pool/a
log_must zfs create $pool/a/child
log_must zfs create -o aclmode=keepdeny $pool/b
log_must zfs inherit aclmode $pool/a
check_state active "one of two"
log_must zfs set aclmode=discard $pool/b
check_state enabled "none of two"

log_must zfs set aclmode=keepdeny $pool/a
log_must zfs set aclmode=keepdeny $pool/a/child
log_must zfs snapshot $pool/a@s
log_must zfs clone -o aclmode=keepdeny $pool/a@s $pool/clone
log_must zfs promote $pool/clone
log_must zfs rename $pool/a $pool/c
log_must zfs destroy -r $pool/c
check_state active "the clone is left"
log_must zpool export $pool
log_must zpool import -d $base.vdev $pool
check_state active "imported"
log_must destroy_dataset $pool/clone -r
check_state enabled "all destroyed"

# A received value below a local one can come back.
log_must zfs create -o aclmode=keepdeny $pool/src
log_must zfs snapshot $pool/src@s
log_must eval "zfs send -p $pool/src@s > $base.stream"
log_must zfs destroy -r $pool/src
check_state enabled "stream"
log_must eval "zfs receive -u $pool/dst < $base.stream"
check_state active "received"
log_must zfs set aclmode=discard $pool/dst
check_state active "received and set"
log_must zfs inherit -S aclmode $pool/dst
log_must test "$(get_prop aclmode $pool/dst)" = "keepdeny"
check_state active "zfs inherit -S"
log_must zfs destroy -r $pool/dst
check_state enabled "received and destroyed"

log_must zpool export $pool
log_must zpool import -d $base.vdev $pool
check_state enabled "imported"

log_pass "the feature is active while aclmode=keepdeny is in use"
