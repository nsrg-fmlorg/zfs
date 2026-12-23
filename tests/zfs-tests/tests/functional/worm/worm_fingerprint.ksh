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

. $STF_SUITE/tests/functional/worm/worm.kshlib

#
# DESCRIPTION:
#	The fingerprint of a committed file tells whether it still is the same.
#
# STRATEGY:
#	1. Take the fingerprint of files, and verify it
#	2. Check that it only depends on the file, not on how it is stored
#	3. Check that an extension is accepted, but another file is not
#	4. Check that a fingerprint that was changed is refused
#

verify_runnable "both"

typeset FP=$TEST_BASE_DIR/worm_fingerprint.fp
typeset FP2=$TEST_BASE_DIR/worm_fingerprint.fp2
typeset STREAM=$TEST_BASE_DIR/worm_fingerprint.stream
typeset COPY=$TESTPOOL/wormcopy

function cleanup
{
	rm -f $FP $FP2 $STREAM
	worm_destroy $COPY $WORMFS
}

function value # file name
{
	awk -v name=$2 '$1 == name { print $2 }' $1
}

log_onexit cleanup
log_assert "Fingerprints tell whether a WORM file is the same"

worm_create
typeset odd=$WORMDIR/$'odd\nname \\ x'
worm_mkcommitted "$odd" 1h
worm_mkfile $WORMDIR/file
log_must set_xattr b two $WORMDIR/file
log_must set_xattr a one $WORMDIR/file
log_mustnot zfs worm fingerprint $WORMDIR/file
log_must zfs worm commit -r 1h $WORMDIR/file

log_must eval "zfs worm fingerprint $WORMDIR/file '$odd' >$FP"
log_must test "$(value $FP sha256 | head -1)" = \
    "$(openssl dgst -sha256 <$WORMDIR/file | awk '{ print $NF }')"
log_must zfs worm verify $FP
log_must eval "zfs worm verify -q <$FP"
log_must test -z "$(zfs worm verify -q $FP)"

# It is the same in a copy that is stored in another way.
log_must zfs snapshot $WORMFS@a
log_must eval "zfs send $WORMFS@a >$STREAM"
log_must eval "zfs receive -o compression=gzip -o recordsize=16k $COPY \
    <$STREAM"
typeset mnt=$(get_prop mountpoint $COPY)
log_must eval "zfs worm fingerprint $mnt/file >$FP2"
for name in size sha256 xattrs uid gid mode mtime commit_time commit_clock \
    expiry object; do
	log_must test "$(value $FP $name | head -1)" = "$(value $FP2 $name)"
done
log_mustnot test "$(value $FP dataset | head -1)" = "$(value $FP2 dataset)"

# An extension is fine.
log_must zfs worm commit -r 2h $WORMDIR/file
log_must zfs worm verify $FP
log_must eval "zfs worm verify $FP | grep 'expiry was .* (allowed)'"

# Another file with the same name is not.
worm_mkcommitted $WORMDIR/gone 1
log_must eval "zfs worm fingerprint $WORMDIR/gone >$FP2"
worm_wait_expired $WORMDIR/gone
log_must zfs worm verify $FP2
log_must rm $WORMDIR/gone
log_mustnot zfs worm verify $FP2
worm_mkcommitted $WORMDIR/gone 1h
log_mustnot zfs worm verify $FP2
log_must eval "zfs worm verify $FP2 | grep 'gone: sha256 was'"

# Nor is a fingerprint that was tampered with, or cut off.
log_must eval "sed 's/^uid 0/uid 1/' $FP >$FP2"
log_mustnot zfs worm verify $FP2
log_must eval "sed '\$d' $FP >$FP2"
log_mustnot zfs worm verify $FP2
log_must eval ">$FP2"
log_mustnot zfs worm verify $FP2

log_pass "Fingerprints tell whether a WORM file is the same"
