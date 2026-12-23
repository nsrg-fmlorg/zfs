# Compare what open(2) and access(2) give with the algorithm in acl(5).
import os,random,subprocess,sys
G,P=2201,2202
SUB={'owner':(2101,[]),'owner+2202':(2101,[P]),'2102':(2102,[]),'2102+grp':(2102,[G]),
 'member':(2103,[G]),'2202':(2104,[P]),'member+2202':(2106,[G,P]),'other':(2105,[])}
def acl(f,ents):
    subprocess.run(['setfacl','--set',','.join(ents),f],check=True)
def rwx(p): return ('r' if p&4 else '-')+('w' if p&2 else '-')+('x' if p&1 else '-')
def model(mode,users,grp,groups,uid,gs):
    u,m,o=mode>>6&7,mode>>3&7,mode&7
    if uid==2101: return u
    if uid in users: return users[uid]&m
    hit=[grp] if G in gs else []
    hit+=[p for g,p in groups.items() if g in gs]
    if not hit: return o
    r=0                         # one entry has to grant all of it
    for b in (4,2,1):
        if any(p&m&b for p in hit): r|=b
    return r
def probe(files,uid,gs):
    r,w=os.pipe(); pid=os.fork()
    if pid==0:
        os.setgroups([2300]+gs); os.setresgid(2300,2300,2300); os.setresuid(uid,uid,uid)
        out=[]
        for f in files:
            g=0
            for b,fl in ((4,os.O_RDONLY),(2,os.O_WRONLY)):
                try: os.close(os.open(f,fl)); g|=b
                except PermissionError: pass
            a=sum(b for b,k in ((4,os.R_OK),(2,os.W_OK),(1,os.X_OK)) if os.access(f,k))
            if a&6!=g: out.append(200+a)        # open and access differ
            else: out.append(a)
        os.write(w,bytes(out)); os._exit(0)
    os.close(w); b=b''
    while True:
        c=os.read(r,65536)
        if not c: break
        b+=c
    os.close(r); os.waitpid(pid,0); return list(b)
def run(d,name,via=None):
    random.seed(1223); os.umask(0)
    n=wide=narrow=let=0; ex=[]
    for case in range(24):
        if case==0: users,grp,groups={2102:0},6,{}
        elif case==1: users,grp,groups={},6,{P:0}
        elif case==2: users,grp,groups={2102:0},6,{P:0}
        else:
            users={2102:random.randrange(8)}; grp=random.randrange(8)
            groups={P:random.randrange(8)}
        ents=['u::rw-','g::'+rwx(grp),'o::r--','m::rwx']+['u:%d:%s'%(k,rwx(v)) for k,v in users.items()]+['g:%d:%s'%(k,rwx(v)) for k,v in groups.items()]
        fs=[]
        for m in range(512):
            f='%s/f%03o'%(d,m)
            open(f,'w').close(); os.chown(f,2101,G); acl_done=False
            fs.append(f)
        subprocess.run(['setfacl','--set',','.join(ents)]+fs,check=True)
        for m,f in enumerate(fs):
            c=f if via is None else f.replace(d,via,1)
            os.chmod(c,m); assert os.stat(c).st_mode&0o777==m
        look=[f if via is None else f.replace(d,via,1) for f in fs]
        for s,(uid,gs) in SUB.items():
            for m,got in enumerate(probe(look,uid,gs)):
                w=model(m,users,grp,groups,uid,gs); n+=1
                if got>=200:
                    ex.append('%s %03o open and access differ'%(s,m)); wide+=1; continue
                if got&~w:
                    wide+=1
                    if (uid in users and uid!=2101): let+=1
                    if len(ex)<4: ex.append('mode %03o %s: %s, not %s (%s)'%(m,s,rwx(got),rwx(w),' '.join(ents)))
                if w&~got:
                    narrow+=1
                    if len(ex)<4: ex.append('mode %03o %s: %s, not %s NARROWER'%(m,s,rwx(got),rwx(w)))
        for f in fs: os.unlink(f)
    print('%-12s checks %6d  more than the ACL gives %5d (named user %5d)  less %d'%(name,n,wide,let,narrow))
    for e in ex: print('    '+e)
    return wide+narrow
bad=0
for a in sys.argv[1:]:
    d,_,v=a.partition('=')
    bad+=run(d,v or d,v or None)
print('TOTAL WRONG',bad)
