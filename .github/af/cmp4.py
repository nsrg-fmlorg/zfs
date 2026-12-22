# cmp4.py DIR: creation under the same parent ACL and umask, four modules.
# base = master, pr = ef122cff60fe, deny = pr with the whole inherited DENY
# kept, draft = aclmode=full.  Counts, against master, the access results
# that got wider and narrower for the owner, a member of the group and
# another user.
import sys,re,glob,collections
R=sys.argv[1]
def load(v):
    d={}
    for f in sorted(glob.glob(f'{R}/**/acl-*-{v}.txt',recursive=True)):
        for l in open(f):
            p=[x.strip() for x in l.rstrip('\n').split(' | ')]
            if len(p) not in (4,5): continue
            m=p[2].split()
            d[p[0]]=dict(cr=p[1],mode=m[0],acl=p[3],acc=p[4] if len(p)>4 else '')
    return d
V={v:load(v) for v in('base','pr','deny','draft')}
print({v:len(V[v]) for v in V})
WHO=('owner','member','other')
def cmp(ref,new,keymap,label):
    n=same=0; wid=collections.Counter(); ex={}; rows=collections.Counter(); modeq=0; modereq=collections.Counter()
    for k,b in sorted(ref.items()):
        t=new.get(keymap(k))
        if t is None: continue
        n+=1
        g=dict(re.findall(r'(\w+)=(\S+)',k)); case=k.split()[2]; obj=k.split()[-1]
        if t['mode']==b['mode']: modeq+=1
        if not b['acc'] or not t['acc']:
            continue
        U=b['acc'].split('/'); T=t['acc'].split('/')
        w=nr=False
        for i in range(3):
            for a1,a2 in zip(U[i],T[i]):
                if a1==a2: continue
                d='WIDER' if a1=='-' else 'narrower'
                if d=='WIDER': w=True
                else: nr=True
                kk=(d,g['ai'],WHO[i],case); wid[kk]+=1; ex.setdefault(kk,(k,b,t))
        rows['wider' if w and not nr else 'narrower' if nr and not w else 'both' if w else 'same']+=1
    print(f'\n##### {label}: {n} objects, mode equal to master in {modeq}; objects with access measured: {dict(rows)}')
    agg=collections.Counter()
    for (d,ai,who,case),c in wid.items(): agg[(d,ai,who)]+=c
    for kk in sorted(agg): print('  ',agg[kk],*kk)
    print('   by case:')
    byc=collections.defaultdict(lambda:collections.Counter())
    for (d,ai,who,case),c in wid.items(): byc[(d,ai,case)][who]+=c
    for kk in sorted(byc): print('    ',*kk,dict(byc[kk]))
    return ex
ident=lambda k:k
for am in ('discard','groupmask','passthrough'):
    sel={k:v for k,v in V['base'].items() if f'am={am} ' in k}
    for v in ('pr','deny','draft'):
        cmp(sel,V[v],ident,f'{v} against master, aclmode={am}')
    ex=cmp(sel,V['draft'],lambda k:k.replace(f'am={am} ','am=full '),f'draft aclmode=full against master aclmode={am}')
    for kk in sorted(ex)[:400]:
        if kk[0]=='WIDER':
            k,b,t=ex[kk]; print('   e.g.',kk,'|',k,'| master',b['mode'],b['acc'],'| full',t['mode'],t['acc'])
# requested mode honoured?
print('\n##### mode equal to 0777 & ~umask (0666 for files is not what cmv asks: it asks 0777)')
for v,am in (('base','discard'),('pr','discard'),('deny','discard'),('draft','discard'),('draft','full'),('base','passthrough'),('draft','passthrough')):
    ok=bad=0
    for k,x in V[v].items():
        if f'am={am} ' not in k: continue
        um=int(re.search(r'um=(\d+)',k).group(1),8)
        if int(x['mode'],8)&0o777==(0o777&~um): ok+=1
        else: bad+=1
    print(f'  {v} aclmode={am}: as requested {ok}, not {bad}')
