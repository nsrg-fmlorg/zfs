import sys,collections as c
for d in sys.argv[1:]:
    K=c.defaultdict(lambda:[0]*8)
    for l in open(d+'/all.txt'):
        f=[x.strip() for x in l.split('|')]; k=K[' '.join(f[0].split()[:2])]; k[0]+=1
        if f[1]!='rc 0': k[1]+=1; continue
        b=f[2].split()[1].split('/')
        for i in (3,4,5):
            a=f[i].split()[1].split('/'); k[2*i-4]+=a[0]!=b[0]; k[2*i-3]+=a[1]!=b[1]
    print('==',d)
    for k in sorted(K): print('%-16s files %d failed %d | owner/member changed: 1st write %d/%d, 2nd %d/%d, chmod %d/%d'%((k,)+tuple(K[k])))
