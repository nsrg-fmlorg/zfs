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
# Read and write system.nfs4_acl directly, for the AFS rights that
# nfs4_getfacl(1) does not show and nfs4_setfacl(1) does not take.
# Rights and flags are written with the letters of FreeBSD's
# setfacl(1), the AFS rights after a '+' with AFS's letters, so that the
# tests read the same on both.
#
# aclscope_nfs4acl.py show <path>
#	One line for each entry: who:perms[+afs]:flags:allow|deny
# aclscope_nfs4acl.py add <path> <uid> <perms[+afs]> <flags>
#	Put an allow entry for the user first.
# aclscope_nfs4acl.py mask <path>
#	The access masks, in hex, one a line.
#

import os
import struct
import sys

XATTR = 'system.nfs4_acl'

# RFC 8881 6.2.1.3.1
PERMS = [('r', 0x1), ('w', 0x2), ('x', 0x20), ('p', 0x4), ('D', 0x40),
         ('d', 0x10000), ('a', 0x80), ('A', 0x100), ('R', 0x8),
         ('W', 0x10), ('c', 0x20000), ('C', 0x40000), ('o', 0x80000),
         ('s', 0x100000)]
# include/sys/zfs_acl.h, ACE_AFS_*
AFS = [('k', 0x800), ('A', 0x1000), ('B', 0x2000), ('C', 0x4000),
       ('D', 0x8000), ('E', 0x04000000), ('F', 0x08000000),
       ('G', 0x10000000), ('H', 0x20000000)]
# RFC 8881 6.2.1.4.1
FLAGS = [('f', 0x1), ('d', 0x2), ('i', 0x8), ('n', 0x4), ('S', 0x10),
         ('F', 0x20), ('I', 0x80)]
IDENTIFIER_GROUP = 0x40


def unpack(buf):
    n, = struct.unpack_from('>I', buf, 0)
    off = 4
    aces = []
    for _ in range(n):
        t, f, m, ln = struct.unpack_from('>IIII', buf, off)
        off += 16
        who = buf[off:off + ln].decode()
        off += (ln + 3) & ~3
        aces.append((t, f, m, who))
    return aces


def pack(aces):
    out = struct.pack('>I', len(aces))
    for t, f, m, who in aces:
        w = who.encode()
        out += struct.pack('>IIII', t, f, m, len(w))
        out += w + b'\0' * (((len(w) + 3) & ~3) - len(w))
    return out


def letters(table, v):
    return ''.join(c if v & b else '-' for c, b in table)


def mask(spec):
    base, _, afs = spec.partition('+')
    m = 0
    for c in base:
        if c != '-':
            m |= dict(PERMS)[c]
    for c in afs:
        if c != '-':
            m |= dict(AFS)[c]
    return m


def show(path):
    for t, f, m, who in unpack(os.getxattr(path, XATTR)):
        perms = letters(PERMS, m)
        if m & sum(b for _, b in AFS):
            perms += '+' + letters(AFS, m)
        if f & IDENTIFIER_GROUP and not who.endswith('@'):
            who = 'group:' + who
        elif not who.endswith('@'):
            who = 'user:' + who
        print('%s:%s:%s:%s' % (who.lower() if who.endswith('@') else who,
              perms, letters(FLAGS, f), 'deny' if t == 1 else 'allow'))


def add(path, uid, spec, flags):
    aces = unpack(os.getxattr(path, XATTR))
    f = 0
    for c in flags:
        f |= dict(FLAGS)[c]
    aces.insert(0, (0, f, mask(spec), uid))
    os.setxattr(path, XATTR, pack(aces))


if __name__ == '__main__':
    cmd, path = sys.argv[1:3]
    if cmd == 'show':
        show(path)
    elif cmd == 'add':
        add(path, *sys.argv[3:6])
    elif cmd == 'mask':
        for _, _, m, _ in unpack(os.getxattr(path, XATTR)):
            print('0x%08x' % m)
    else:
        sys.exit('unknown command %s' % cmd)
