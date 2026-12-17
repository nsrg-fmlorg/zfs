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

#
# aclscope_lock.py <r|w> <fcntl|flock> <path>
#
# Open path for reading (r) or for reading and writing (w), and take a
# shared (r) or an exclusive (w) lock on it, with fcntl(2) F_SETLK or
# with flock(2), without waiting.  Exits 0 with the lock taken, 1 when
# the lock is refused, 2 when the open is.
#

import fcntl
import os
import sys

kind, how, path = sys.argv[1:4]
try:
    fd = os.open(path, os.O_RDONLY if kind == 'r' else os.O_RDWR)
except OSError as e:
    print('open: %s' % os.strerror(e.errno), file=sys.stderr)
    sys.exit(2)
op = (fcntl.LOCK_SH if kind == 'r' else fcntl.LOCK_EX) | fcntl.LOCK_NB
try:
    if how == 'fcntl':
        fcntl.lockf(fd, op)
    else:
        fcntl.flock(fd, op)
except OSError as e:
    print('%s: %s' % (how, os.strerror(e.errno)), file=sys.stderr)
    sys.exit(1)
print('%s %s locked' % (how, kind))
