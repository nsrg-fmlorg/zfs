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
# Copyright (c) 2026, Showta Ishizaki. All rights reserved.
#

. $STF_SUITE/tests/functional/approval/approval.kshlib

#
# DESCRIPTION:
#	What could not be created all the way is taken back without an approval, and
#	nothing else is.
#
# STRATEGY:
#	1. Fail to create and to clone with properties that are refused.
#	2. Interrupt a receive into a protected tree and start over.
#

verify_runnable "global"

log_assert "Unfinished datasets need no approval"
log_onexit appr_cleanup

appr_setup

log_must zfs create $PROT/fs
log_must dd if=/dev/urandom of=$APPR_DIR/mnt/prot/fs/f bs=1M count=8
log_must zfs snapshot $PROT/fs@s
log_must eval "zfs send $PROT/fs@s > $APPR_DIR/full"
appr_enroll

log_mustnot zfs create -o approval=off $PROT/new
appr_gone $PROT/new
log_mustnot zfs create -V 16M -o approval=off $PROT/new
appr_gone $PROT/new
log_mustnot zfs clone -o approval=off $PROT/fs@s $PROT/new
appr_gone $PROT/new
log_must zfs clone $PROT/fs@s $PROT/clone
appr_refused zfs destroy $PROT/clone

# Part of a stream, with and without the state to resume from.
log_must eval "head -c 3000000 $APPR_DIR/full > $APPR_DIR/part"
log_mustnot eval "zfs receive $PROT/recv < $APPR_DIR/part"
appr_gone $PROT/recv
log_mustnot eval "zfs receive -s $PROT/recv < $APPR_DIR/part"
log_must zfs receive -A $PROT/recv
appr_gone $PROT/recv
log_must eval "zfs receive $PROT/recv < $APPR_DIR/full"
appr_refused zfs destroy $PROT/recv@s
appr_refused zfs destroy -r $PROT/recv

log_pass "Unfinished datasets need no approval"
