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

verify_runnable "global"
is_linux || log_unsupported "Not tested on this platform yet"

default_setup_noexit "${DISKS%% *}"
log_must truncate -s 3G $TEST_BASE_DIR/zmove.img
log_must zpool create -O compression=lz4 -O mountpoint=none $DSTPOOL \
    $TEST_BASE_DIR/zmove.img
log_pass
