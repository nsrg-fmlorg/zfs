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
# Copyright (c) 2026, Showta Ishizaki
#

# DESCRIPTION:
#	The cold vdev sees only ciphertext, and raw streams stay valid.
#
# STRATEGY:
#	1. Move an encrypted file with a pattern in it.  The pattern must not
#	   be on the vdev.
#	2. Move a file of an unencrypted dataset.  The pattern must be there,
#	   or the first test means nothing.
#	3. Send raw increments across the move, and scrub without the key.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

function cleanup
{
	datasetexists $COLD_POOL/enc && destroy_dataset $COLD_POOL/enc -r
	cold_cleanup
}

log_assert "Encrypted data moves as ciphertext"
log_onexit cleanup

typeset pattern="THIS-IS-THE-PLAINTEXT"

cold_setup
log_must eval "echo password | zfs create -o encryption=on \
    -o keyformat=passphrase -o coldtier=on -o compression=off \
    -o mountpoint=$COLD_DIR/enc $COLD_POOL/enc"
cold_text $COLD_DIR/enc/a $pattern
typeset sum=$(xxh128digest $COLD_DIR/enc/a)
log_must zfs snapshot $COLD_POOL/enc@1
log_must zfs rewrite -P -T cold $COLD_DIR/enc/a
cold_between $(cold_alloc) $((8 << 20)) $((9 << 20))
log_must zfs snapshot $COLD_POOL/enc@2
log_mustnot grep -q $pattern $COLD_DIR/cold

log_must eval "zfs send -w $COLD_POOL/enc@1 >$COLD_DIR/full"
log_must eval "zfs send -w -i @1 $COLD_POOL/enc@2 >$COLD_DIR/incr"
log_must eval "zfs send -w $COLD_POOL/enc@2 >$COLD_DIR/full2"
log_must zfs unmount $COLD_POOL/enc
log_must zfs unload-key $COLD_POOL/enc
log_must zpool scrub -w $COLD_POOL
log_must check_pool_status $COLD_POOL "errors" "No known data errors"

log_must eval "zfs receive -u $COLD_POOL/recv <$COLD_DIR/full"
log_must eval "zfs receive -u $COLD_POOL/recv <$COLD_DIR/incr"
log_must eval "zfs receive -u $COLD_POOL/recv2 <$COLD_DIR/full2"
for fs in enc recv recv2; do
	log_must eval "echo password | zfs load-key $COLD_POOL/$fs"
	cold_mount $COLD_POOL/$fs $COLD_DIR/$fs
	log_must test "$(xxh128digest $COLD_DIR/$fs/a)" = "$sum"
done

cold_text $COLD_MNT/a $pattern
log_must zfs rewrite -P -T cold $COLD_MNT/a
sync_pool $COLD_POOL
log_must grep -q $pattern $COLD_DIR/cold

log_pass "Encrypted data moves as ciphertext"
