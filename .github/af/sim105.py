# 10.5 of acls-update-06 on the ACL of 10.7.3 and on that of today's ZFS chmod,
# rwx only.  revoke: AddToDenied() as written; neg: OWNER@/GROUP@ DENY in the
# negative sense counted for the sets after them.
def full(m):
    a=[]
    for w in range(3):
        b=(m>>(6-3*w))&7; a.append(('A',w,b))
        if b!=7: a.append(('D',w,7&~b))
    return a
def zfs(m):   # acl_trivial_access_masks()
    o,g,e=(m>>6)&7,(m>>3)&7,m&7
    d1=~o&(g|e)&7; al=o&~g&e; d2=~g&e&7
    a=[]
    if al: a.append(('A',0,al))
    if d1: a.append(('D',0,d1))
    if d2: a.append(('D',1,d2))
    return a+[('A',0,o),('A',1,g),('A',2,e)]
def calc(acl,revoke,neg):
    r=0
    for c in range(3):
        A=D=0
        for t,w,m in acl:
            if t=='A':
                if w>=c: A|=m&~D
            elif w>=c or neg:
                ov=A&m
                if revoke: A&=~ov
                D|=m&~ov
        r=r<<3|(A&~D)
    return r
for n,f in (('10.7.3',full),('zfs chmod',zfs)):
    for rv in (1,0):
        for ng in (1,0):
            bad=[m for m in range(512) if calc(f(m),rv,ng)!=m]
            print(n,'revoke',rv,'neg',ng,'differ',len(bad),' '.join('%03o>%03o'%(m,calc(f(m),rv,ng)) for m in (0o644,0o755,0o070) if m in bad))
