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
#	A send stream of a file system with aclscope=directory says so, and is
#	refused by a pool where the property cannot be set to directory.
#
# STRATEGY:
#	1. Send a file system with aclscope=directory, one that inherits it,
#	   and one with aclscope=file, with and without properties.
#	2. Verify that only the first two are refused by a pool without the
#	   aclscope feature, and leave nothing behind.
#	3. Verify that a pool with the feature receives them, with the value
#	   from the stream, or from zfs receive -o.
#	4. Set aclscope back to file, and verify that the new stream is
#	   received without the feature.
#

verify_runnable "global"

typeset src=aclscope_src
typeset old=aclscope_old
typeset new=aclscope_new
typeset base=$TEST_BASE_DIR/aclscope_send

function cleanup
{
	typeset p

	for p in $src $old $new; do
		poolexists $p && destroy_pool $p
	done
	rm -f $base.*
}

log_assert "a pool without the aclscope feature refuses aclscope=directory"
log_onexit cleanup

log_must mkfile $MINVDEVSIZE $base.src $base.old $base.new
log_must zpool create $src $base.src
log_must zpool create -o feature@aclscope=disabled $old $base.old
log_must zpool create $new $base.new

log_must zfs create -o aclscope=directory $src/dir
log_must zfs create $src/dir/child
log_must zfs create $src/file
log_must zfs snapshot -r $src@s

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

# The inherited value is sent by -p as a received one only for dir itself.
log_must eval "zfs send -p $src/dir@s | zfs receive -u $new/dir"
log_must test "$(get_prop aclscope $new/dir)" = "directory"
log_must eval "zfs send $src/dir/child@s |
    zfs receive -u -o aclscope=directory $new/child"
log_must test "$(get_prop aclscope $new/child)" = "directory"
log_must eval "zfs send -R $src/dir@s | zfs receive -u $new/all"
log_must test "$(get_prop aclscope $new/all/child)" = "directory"

log_must zfs set aclscope=file $src/dir
log_must eval "zfs send $src/dir/child@s | zfs receive -u $old/child"

log_pass "a pool without the aclscope feature refuses aclscope=directory"
