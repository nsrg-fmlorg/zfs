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
#	On FreeBSD under aclscope=directory a credential with uid
#	0xffffffff is not taken for the owner of every file.
#
# STRATEGY:
#	1. Give everyone@ lookup on a directory and nothing on its files.
#	2. Read a file as uid 0xffffffff; expect EACCES.
#

verify_runnable "global"

if ! is_freebsd; then
	log_unsupported "FreeBSD only"
fi

log_assert "aclscope=directory: uid 0xffffffff owns nothing"
log_onexit aclscope_cleanup

aclscope_on
d=$TESTDIR/d
f=$d/f
log_must mkdir $d
log_must eval "echo one > $f"
log_must chmod 0644 $f
aclscope_dir $d $ZFS_ACL_STAFF1 x c
aclscope_add $d everyone@ x d allow

out=$(python3 -c '
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
os.setgroups([])
os.setgid(65534)
if libc.setuid(ctypes.c_uint(0xffffffff)) != 0:
	print("setuid", ctypes.get_errno())
	sys.exit(0)
try:
	with open(sys.argv[1]) as fp:
		fp.read()
except OSError as e:
	print("error", e.errno)
	sys.exit(0)
print("read")' $f)
log_note "uid 0xffffffff: $out"
[[ $out == setuid* ]] && log_unsupported "setuid(0xffffffff) refused: $out"
[[ $out == read ]] && log_fail "uid 0xffffffff read a file it has no right to"

log_pass "aclscope=directory: uid 0xffffffff owns nothing"
