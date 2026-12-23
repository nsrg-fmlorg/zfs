# random NFSv4 ACLs in any order; a client sorts them and adds an entry
import sys, random
from samba.samba3 import param as s3param, libsmb_samba_internal as libsmb
from samba import credentials, NTSTATUSError
from samba.dcerpc import security as S
conf, share, n, seed = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
random.seed(seed)
lp = s3param.get_context(); lp.load(conf)
c = credentials.Credentials(); c.guess(lp); c.set_username('m1'); c.set_password('pw12345')
conn = libsmb.Conn('127.0.0.1', share, lp, c)
INFO = S.SECINFO_OWNER | S.SECINFO_GROUP | S.SECINFO_DACL
R, W, X = 1, 2, 0x20
ALL = R | W | X
def ace(t, sid, mask, flags=0):
    a = S.ace(); a.type = t; a.flags = flags; a.access_mask = mask; a.trustee = sid; return a
def setacl(f, aces):
    sd = S.descriptor(); sd.type = S.SEC_DESC_SELF_RELATIVE | S.SEC_DESC_DACL_PRESENT
    d = S.acl(); d.revision = 2; d.aces = aces; d.num_aces = len(aces); sd.dacl = d
    conn.set_sd(f, sd, S.SECINFO_DACL)
def get(f):
    return conn.get_sd(f, INFO)
def access(aces, sids):
    got = seen = 0
    for a in aces:
        if a.flags & S.SEC_ACE_FLAG_INHERIT_ONLY or str(a.trustee) not in sids: continue
        new = a.access_mask & ALL & ~seen
        seen |= new
        if a.type == S.SEC_ACE_TYPE_ACCESS_ALLOWED: got |= new
    return got
def show(aces): return [(a.type, a.flags, str(a.trustee), hex(a.access_mask)) for a in aces]
WORLD = S.dom_sid('S-1-1-0'); U = [S.dom_sid('S-1-22-1-%d' % u) for u in (3201, 3202)]; O1 = S.dom_sid('S-1-22-1-3203')
changed = failed = lost = 0
for i in range(n):
    name = '%s%d-%d' % (share, seed, i)
    f = conn.create(name, DesiredAccess=S.SEC_FLAG_MAXIMUM_ALLOWED, CreateDisposition=2, ShareAccess=7)
    sd = get(f); own, grp = sd.owner_sid, sd.group_sid
    who = [own, grp, WORLD] + U
    inh = random.choice([0, 0, S.SEC_ACE_FLAG_INHERITED_ACE])
    setacl(f, [ace(random.randint(0, 1), random.choice(who), random.randint(1, 7) & 3 | random.choice([0, X]) or R)
               for _ in range(random.randint(2, 7))] + [ace(0, own, S.SEC_STD_READ_CONTROL | S.SEC_STD_WRITE_DAC)])
    b = get(f).dacl.aces
    new = ace(random.randint(0, 1), O1, R | W)
    setacl(f, sorted(b + [new], key=lambda a: (bool(a.flags & 0x10), a.type == 0)))
    a = get(f).dacl.aces
    P = [{str(own), str(grp)}, {str(own)}, {str(grp)}, {str(U[0]), str(grp)}, {str(U[1])}, set()]
    if any(access(a, p | {str(WORLD)}) != access(b, p | {str(WORLD)}) for p in P):
        changed += 1
        if changed <= 2: print('changed', show(b), show(a))
    if new.type == 1 and access(a, {str(O1), str(WORLD)}) & (R | W): lost += 1
    conn.close(f)
print('%s seed %d files %d access changed %d added DENY without effect %d' % (share, seed, n, changed, lost))
