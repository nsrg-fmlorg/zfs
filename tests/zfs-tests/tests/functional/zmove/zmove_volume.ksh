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
#	zmove moves a volume that is in use to another pool.
#
# STRATEGY:
#	1. Move a volume there and back while it is written to
#	2. Verify that nothing is lost
#

verify_runnable "global"
log_onexit cleanup_zmove
log_assert "zmove moves a volume in use to another pool"

src=$SRCPOOL/movevol
dst=$DSTPOOL/movevol
log_must zfs create -s -V 256M -o volblocksize=8K $src
block_device_wait /dev/zvol/$src
dev=$(readlink -f /dev/zvol/$src)
log_must dd if=/dev/urandom of=$dev bs=1M count=64 seek=64
log_must zfs snapshot $src@one
rm -f $LEDGER
start_writer $dev

for i in 1 2; do
	log_must zmove start -D -v -t 20 -i 1 $src $dst
	check_writer
	log_must test "$(readlink -f /dev/zvol/$dst)" = "$dev"
	log_must test "$(get_prop readonly $dst)" = off
	log_mustnot datasetexists $src
	t=$src
	src=$dst
	dst=$t
	sleep 1
done
stop_writer
check_moved $src /dev/zvol/$src

log_pass "zmove moves a volume in use to another pool"
