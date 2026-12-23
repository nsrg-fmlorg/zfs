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
# Copyright (c) 2026, Showta Ishizaki <zakinko@snowrabbit.org>
#

. $STF_SUITE/tests/functional/worm/worm.kshlib

#
# DESCRIPTION:
#	Nothing can change a committed file, not even as root.
#
# STRATEGY:
#	For every way to change a file:
#	1. Check that it works on a file that is not committed
#	2. Check that it does not on one that is, and that nothing changed
#

verify_runnable "both"
log_onexit worm_destroy $WORMFS
log_assert "Committed files cannot be changed"

typeset ops="write append ftruncate extend truncate open_trunc mmap mprotect
    copy chmod fchmod chown utimes link unlink rename replace setxattr rmxattr
    flags punch"
is_linux && ops+=" clone fallocate exchange setacl"

for props in "xattr=sa" "xattr=on" "sync=always"; do
	for op in $ops; do
		worm_create $WORMFS -o acltype=posix -o $props
		for file in plain committed; do
			worm_mkfile $WORMDIR/$file
			log_must set_xattr before value $WORMDIR/$file
			worm_mkfile $WORMDIR/$file.other
		done
		[[ $op == "link" ]] &&
		    log_must rm $WORMDIR/plain.other $WORMDIR/committed.other

		log_must worm_try $op $WORMDIR/plain $WORMDIR/plain.other

		log_must zfs worm commit -r 1h $WORMDIR/committed
		print="$(worm_print $WORMDIR/committed)"
		log_mustnot worm_try $op $WORMDIR/committed \
		    $WORMDIR/committed.other
		worm_verify $WORMDIR/committed "$print"
		log_must test "$(get_xattr before $WORMDIR/committed)" = value

		# what is on disk must be the same
		log_must zfs unmount $WORMFS
		log_must zfs mount $WORMFS
		worm_verify $WORMDIR/committed "$print"

		worm_destroy $WORMFS
	done
done

log_pass "Committed files cannot be changed"
