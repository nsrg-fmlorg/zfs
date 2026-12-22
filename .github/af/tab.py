import sys,collections
R={}
for l in open(sys.argv[1]):
    p=[x.strip() for x in l.split(' | ')]
    if len(p)<4: print('?',l[:200]); continue
    v,k,c,m,t,s=p[0].split(); q=p[2].split(); R[(k,c,m,t,s)]=(p[1],q[0],q[1].split('/') if len(q)>1 else None,p[3])
def add(a,b): return ''.join(x if x!='-' else y for x,y in zip(a,b))
C=collections.Counter(); ex=collections.defaultdict(list)
for (k,c,m,t,s),(rc,mode,a,acl) in sorted(R.items()):
    if s[0]=='0': base=a; bm=mode; continue
    w=list(base)
    if s[2:].startswith(('add-o1','add-m2')): w[2]=add(w[2],'r--')
    if s[2:].startswith('add-m2'): w[1]=add(w[1],'-s-' if 0 else '--x') if k=='file' else add(w[1],'-s-')
    if s[2:].startswith('deny'): w[2]='-'+w[2][1:]
    key=(k,s[2:]); C[key,'n']+=1
    if rc!='rc 0': C[key,'rc']+=1; ex[key,'rc'].append((c,m,rc))
    if a!=w:
        C[key,'other']+=1; ex[key,'other'].append((c,m,'want','/'.join(w),'got','/'.join(a)))
    if any(x!='-' and y=='-' for g,h in zip(a,w) for x,y in zip(g,h)): C[key,'wider']+=1; ex[key,'wider'].append((c,m,'/'.join(w),'/'.join(a)))
    if a[0].strip('-')=='' and base[0].strip('-'): C[key,'owner locked out']+=1
    if mode!=bm: C[key,'mode moved']+=1; ex[key,'mode moved'].append((c,m,bm,mode))
for key in sorted({k for k,_ in C}):
    print(*key,{n:C[key,n] for n in ('n','rc','other','wider','owner locked out','mode moved')})
    for n in ('rc','other','wider','mode moved'):
        for e in ex[key,n][:int(sys.argv[2]) if len(sys.argv)>2 else 0]: print('   ',n,*e)
