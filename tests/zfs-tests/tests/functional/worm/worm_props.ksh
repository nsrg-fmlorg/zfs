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
#	The WORM properties limit the retention period, and cannot be relaxed
#	in compliance mode.
#
# STRATEGY:
#	1. Check the default and the limits
#	2. Check what a new file system starts out with
#	3. Check what can be changed in compliance mode
#

verify_runnable "global"

POOL=worm_props
FS=$POOL/fs

log_onexit worm_pool_destroy $POOL
log_assert "The WORM properties are observed, and stick in compliance mode"

log_must truncate -s 512m $TEST_BASE_DIR/$POOL.vdev
log_mustnot zpool create -O worm=enterprise $POOL $TEST_BASE_DIR/$POOL.vdev
worm_pool_create $POOL
log_must test "$(get_pool_prop feature@worm $POOL)" = "enabled"

worm_create $FS
log_must test "$(get_pool_prop feature@worm $POOL)" = "active"
log_mustnot zfs set worm=bogus $FS
log_mustnot zfs set wormclock=5 $FS
log_mustnot zfs set wormretention=99999999999 $FS
log_mustnot zfs inherit worm $FS

log_must zfs set wormretention=100 $FS
worm_mkfile /$FS/default
log_must zfs worm commit /$FS/default
log_must test $(worm_remaining /$FS/default) -le 100
log_must test $(worm_remaining /$FS/default) -gt 80

log_must zfs set wormretentionmin=1000 $FS
log_must zfs set wormretentionmax=2000 $FS
worm_mkfile /$FS/limits
log_mustnot zfs worm commit -r 999 /$FS/limits
log_mustnot zfs worm commit -r 2001 /$FS/limits
log_must zfs worm commit /$FS/limits
log_must test $(worm_remaining /$FS/limits) -gt 980

# A new file system gets the values of its parent.
log_must zfs create $FS/child
log_must test "$(get_prop worm $FS/child)" = "enterprise"
log_must test "$(get_prop wormretentionmin $FS/child)" = "1000"
log_must zfs create -o worm=off $FS/child2
log_must test "$(get_prop worm $FS/child2)" = "off"
log_must test "$(get_prop worm $FS)" = "enterprise"

# In enterprise mode everything can be changed.
log_must zfs set wormretentionmin=500 $FS
log_must zfs set worm=off $FS
log_must zfs set worm=compliance $FS

for prop in worm=off worm=enterprise wormretentionmin=499 wormretention=99 \
    wormretentionmax=1999; do
	log_mustnot zfs set $prop $FS
done
log_must test "$(get_prop worm $FS)" = "compliance"
log_must zfs set wormretentionmin=501 $FS
log_must zfs set wormretention=600 $FS
log_must zfs set wormretentionmax=2001 $FS
log_must zfs set wormretentionmax=0 $FS
log_mustnot zfs set wormretentionmax=5000 $FS

log_must zpool export $POOL
log_must zpool import -d $TEST_BASE_DIR $POOL
log_must test "$(get_prop worm $FS)" = "compliance"
log_must test "$(get_prop wormretentionmin $FS)" = "501"
log_mustnot zfs set worm=off $FS

log_pass "The WORM properties are observed, and stick in compliance mode"
