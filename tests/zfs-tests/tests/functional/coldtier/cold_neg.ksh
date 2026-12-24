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
#	What does not belong in the cold class doesn't get there.
#
# STRATEGY:
#	1. The feature must be enabled to add a cold vdev, or to use the
#	   property.
#	2. Datasets take part only when asked to, off is the default.
#	3. Deduplicated blocks, and those without a checksum, stay.
#	4. Bad combinations of options are refused.
#	5. A cold vdev can't hold a pool on its own.
#

. $STF_SUITE/tests/functional/coldtier/coldtier.kshlib

verify_runnable "global"

log_assert "What does not belong in the cold class doesn't get there"
log_onexit cold_cleanup

typeset -i M=$((1024 * 1024))

log_must mkdir -p $COLD_DIR $COLD_MNT
log_must truncate -s 512m $COLD_DIR/normal $COLD_DIR/cold
log_mustnot zpool create -f $COLD_POOL cold $COLD_DIR/cold
log_must zpool create -f -o feature@cold_class=disabled $COLD_POOL \
    $COLD_DIR/normal
log_mustnot zpool add -f $COLD_POOL cold $COLD_DIR/cold
log_mustnot zfs create -o coldtier=on $COLD_FS
log_must zpool set feature@cold_class=enabled $COLD_POOL
log_must zfs create -o mountpoint=$COLD_MNT -o compression=off $COLD_FS
log_must test "$(get_prop coldtier $COLD_FS)" = off
cold_file a
log_must zfs set coldtier=on $COLD_FS
log_mustnot zfs rewrite -P -T cold $COLD_MNT/a
log_must test "$(get_pool_prop feature@cold_class $COLD_POOL)" = enabled

log_must zpool add -f $COLD_POOL cold $COLD_DIR/cold
log_must test "$(get_pool_prop feature@cold_class $COLD_POOL)" = active
log_must zfs inherit coldtier $COLD_FS
log_mustnot zfs rewrite -P -T cold $COLD_MNT/a
log_must zfs set coldtier=on $COLD_FS
log_mustnot zfs rewrite -T cold $COLD_MNT/a
log_mustnot zfs rewrite -P -T warm $COLD_MNT/a
log_mustnot zfs rewrite -P -a 1d $COLD_MNT/a
for age in 0 -1 1x x "" 99999999999999999999; do
	log_mustnot zfs rewrite -P -T cold -a "$age" $COLD_MNT/a
done
cold_between $(cold_alloc) 0 $M

for prop in dedup=on checksum=off; do
	log_must zfs create -o $prop -o coldtier=on $COLD_FS/x
	log_must dd if=/dev/urandom of=$COLD_MNT/x/a bs=1M count=16
	sync_pool $COLD_POOL
	log_must zfs rewrite -P -T cold $COLD_MNT/x/a
	cold_between $(cold_alloc) 0 $M
	log_must zfs destroy $COLD_FS/x
done

# Data in the class must have somewhere to go before the vdev can leave.
log_must zfs rewrite -P -T cold $COLD_MNT/a
log_must zfs rewrite -P -T normal $COLD_MNT/a
cold_settle
log_must zpool remove -w $COLD_POOL $COLD_DIR/cold
cold_settle
log_must test "$(get_pool_prop feature@cold_class $COLD_POOL)" = enabled
log_must zpool scrub -w $COLD_POOL
log_must check_pool_status $COLD_POOL "errors" "No known data errors"

log_pass "What does not belong in the cold class doesn't get there"
