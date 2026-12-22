# chmtab.py chmod-draft.txt: one line per aclmode from the chmod measurements.
import sys,re,collections
rows=collections.defaultdict(list); rt={}
for l in open(sys.argv[1]):
    p=[x.strip() for x in l.rstrip('\n').split(' | ')]
    m=re.match(r'\S+ am=(\S+) chmod (\S+) (\d+)$',p[0])
    if m and len(p)>=6:
        rows[m.group(1)].append(dict(case=m.group(2),req=int(m.group(3),8),rc=p[1],before=p[2].split()[-1],mode=int(p[3].split()[1],8),acc=p[3].split()[2],acl=p[4].split(),again=p[5]))
    m=re.match(r'\S+ am=(\S+) rt (\S+)$',p[0])
    if m: rt[(m.group(1),m.group(2))]=p[-1]
def rfc(acl):
    m=0
    for who,sh in (('owner@',6),('group@',3),('everyone@',0)):
        al=set(); de=set()
        for e in acl:
            q=e.split(':')
            if q[0] not in (who,'everyone@') or 'i' in q[2]: continue
            b=set(q[1])-{'-'}
            if q[-1]=='allow': al|=b-de
            elif q[-1]=='deny': de|=b-al
        m|=((4 if 'r' in al else 0)|(2 if {'w','p'}<=al else 0)|(1 if 'x' in al else 0))<<sh
    return m
def want(req):
    return '/'.join(''.join(c if (req>>s)&b else '-' for c,b in zip('rwx',(4,2,1))) for s in (6,3,0))
for am,rs in rows.items():
    n=len(rs); refused=sum(r['rc']!='rc 0' for r in rs); rs=[r for r in rs if r['rc']=='rc 0']
    c=collections.Counter(); ex=collections.defaultdict(list)
    for r in rs:
        w=want(r['req'])
        if r['mode']!=r['req']: c['mode not as set']+=1; ex['mode not as set'].append(f"{r['case']} {r['req']:03o}->{r['mode']:03o}")
        if rfc(r['acl'])!=r['req']: c['mode by RFC 8881 6.3.2 not as set']+=1; ex['mode by RFC 8881 6.3.2 not as set'].append(f"{r['case']} {r['req']:03o}->{rfc(r['acl']):03o}")
        wider=any(a!='-' and b=='-' for a,b in zip(r['acc'],w)); nar=any(a=='-' and b!='-' for a,b in zip(r['acc'],w))
        if wider: c['someone has more than the mode']+=1; ex['someone has more than the mode'].append(f"{r['case']} {r['req']:03o} {r['acc']}")
        if nar: c['someone has less than the mode']+=1; ex['someone has less than the mode'].append(f"{r['case']} {r['req']:03o} {r['acc']}")
        if not wider and not nar: c['access is what the mode says']+=1
        # granted now, refused before, and not because the mode bit was added
        old=0o644
        gain=[i for i,(a,b) in enumerate(zip(r['acc'],r['before'])) if a!='-' and b=='-' and want(old)[i]!='-']
        if gain: c['refused before by an entry, allowed after']+=1; ex['refused before by an entry, allowed after'].append(f"{r['case']} {r['req']:03o} {r['before']}->{r['acc']}")
        ty=[e.split(':')[-1] for e in r['acl']]
        if 'deny' in ty and 'allow' in ty and ty.index('allow')<len(ty)-1-ty[::-1].index('deny'): c['a deny after an allow']+=1
        if r['again']!='again same': c['second chmod changes it']+=1; ex['second chmod changes it'].append(f"{r['case']} {r['req']:03o}")
        c['entries max']=max(c['entries max'],len(ty))
    print(f"== aclmode={am}: {n} chmods, refused {refused}")
    for k in ('mode not as set','mode by RFC 8881 6.3.2 not as set','access is what the mode says','someone has more than the mode','someone has less than the mode','refused before by an entry, allowed after','a deny after an allow','second chmod changes it','entries max'):
        print(f"   {k}: {c[k]}", ('e.g. '+'; '.join(ex[k][:4])) if ex[k] else '')
    print('   512 modes read back:', ', '.join(f"{k[1]}: {v}" for k,v in rt.items() if k[0]==am))
