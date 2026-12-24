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
# https://www.illumos.org/license/CDDL.
#

#
# Copyright (c) 2026, Showta Ishizaki
#

. $STF_SUITE/tests/functional/zmove/zmove.kshlib

#
# DESCRIPTION:
#	An encrypted dataset is moved as raw data, once its key is loaded.
#
# STRATEGY:
#	1. Move a file system with a key that has to be typed.  Verify that it
#	   stays in service
#	2. Load the key for the copy, and verify that it is moved, still
#	   encrypted with the same key
#

verify_runnable "global"
log_onexit cleanup_zmove
log_assert "zmove moves an encrypted file system"

src=$SRCPOOL/crypt
dst=$DSTPOOL/crypt
log_must eval "echo password | zfs create -o encryption=on \
    -o keyformat=passphrase $src"
mnt=$(get_prop mountpoint $src)
rm -f $LEDGER
start_writer $mnt/file

log_mustnot zmove start -i 1 $src $dst
log_must test "$(findmnt -no SOURCE $mnt)" = "$src"
check_writer
log_must eval "echo password | zfs load-key $dst"
log_must zmove start -i 1 $src $dst
log_must test "$(findmnt -no SOURCE $mnt)" = "$dst"
log_must test "$(get_prop encryptionroot $dst)" = "$dst"
sleep 1
stop_writer
log_must dataset_move verify $mnt/file $LEDGER
log_must zfs unmount $dst
log_must zfs unload-key $dst
log_must eval "echo password | zfs load-key $dst"
log_must zfs mount $dst
log_must dataset_move verify $mnt/file $LEDGER

log_pass "zmove moves an encrypted file system"
