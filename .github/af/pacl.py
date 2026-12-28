#!/usr/bin/env python3
"""Compare the kernel's answer with acl(5) after chmod, for user and group entries."""
import collections, os, struct, sys

OWNER, GROUP, NAMED = 3001, 4010, 3002
UNDEF = 0xffffffff

def encode(entries):
    order = {1: 0, 2: 1, 4: 2, 8: 3, 16: 4, 32: 5}
    entries = sorted(entries, key=lambda e: (order[e[0]], e[2]))
    return struct.pack('<I', 2) + b''.join(struct.pack('<HHI', *e) for e in entries)

def worker(uid, gids):
    """A process with these ids; answers one byte of rwx for each byte read."""
    r1, w1 = os.pipe()
    r2, w2 = os.pipe()
    if os.fork() == 0:
        os.close(w1); os.close(r2)
        os.setgroups(gids)
        os.setresgid(gids[0], gids[0], gids[0])
        os.setresuid(uid, uid, uid)
        while os.read(r1, 1):
            got = sum(b for b in (4, 2, 1) if os.access('f', b))
            os.write(w2, bytes([got]))
        os._exit(0)
    os.close(r1); os.close(w2)
    return lambda: (os.write(w1, b'x'), os.read(r2, 1)[0])[1]

def expect(uid, gids, mode, gobj, users, groups):
    """acl(5); the mask entry is the group bits of the mode."""
    if uid == OWNER:
        return mode >> 6 & 7
    mask = mode >> 3 & 7
    if uid in users:
        return users[uid] & mask
    hit = [gobj] if GROUP in gids else []
    hit += [p for g, p in groups.items() if g in gids]
    if hit:
        got = 0
        for p in hit:
            got |= p
        return got & mask
    return mode & 7

def main():
    os.chdir(sys.argv[1])
    os.umask(0)
    open('f', 'w').close()
    os.chown('f', OWNER, GROUP)
    who = {
        'owner': (OWNER, [4099]), 'owner in 4020': (OWNER, [4020]),
        'named': (NAMED, [4099]), 'named in owning group': (NAMED, [GROUP]),
        'named in 4020': (NAMED, [4020]),
        'group': (3003, [GROUP]), '4020': (3003, [4020]), '4030': (3003, [4030]),
        '4020+4030': (3003, [4020, 4030]), 'group+4020': (3003, [GROUP, 4020]),
        'other': (3003, [4099]),
    }
    ask = {k: worker(*v) for k, v in who.items()}
    count = collections.Counter()
    sample = {}

    def run(label, gobj, users, groups, denied):
        ents = [(1, 7, UNDEF), (4, gobj, UNDEF), (16, 7, UNDEF), (32, 7, UNDEF)]
        ents += [(2, p, u) for u, p in users.items()]
        ents += [(8, p, g) for g, p in groups.items()]
        os.setxattr('f', 'system.posix_acl_access', encode(ents))
        for mode in range(512):
            os.chmod('f', mode)
            assert os.stat('f').st_mode & 0o777 == mode
            for k, (uid, gids) in who.items():
                got, want = ask[k](), expect(uid, gids, mode, gobj, users, groups)
                zero = 'group bits clear' if not mode & 0o70 else 'group bits set'
                count[label, zero, 'checks'] += 1
                if got != want:
                    count[label, zero, 'not as acl(5)'] += 1
                if denied(uid, gids) & got:
                    count[label, zero, 'denied permission given'] += 1
                    sample.setdefault((label, zero), (oct(mode), k, got))

    # A DENY for a user: every entry value is "what is left" of every DENY.
    for gobj in range(8):
        for left in range(8):
            run('user entry', gobj, {NAMED: left}, {},
                lambda u, g, d=7 & ~left: d if u == NAMED else 0)
    # A DENY for group 4020, first stored alone, then withheld from the others.
    for deny in range(1, 8):
        left = 7 & ~deny
        hit = lambda u, g, d=deny: d if 4020 in g and u != OWNER else 0
        run('group entry alone', 7, {}, {4020: left, 4030: 7}, hit)
        run('group, withheld from the others', left, {}, {4020: left, 4030: left}, hit)
        # A member of 4020 with a user entry, which is used instead of the groups'.
        run('group, with a user entry that has all', left, {NAMED: 7},
            {4020: left, 4030: left}, hit)
        run('group, withheld from the user entry too', left, {NAMED: left},
            {4020: left, 4030: left}, hit)
    print(os.uname().release, sys.argv[1])
    for k in sorted(count):
        print('%9d  %s' % (count[k], ' / '.join(k)))
    for k, v in sorted(sample.items()):
        print('  first:', k, v)

main()
