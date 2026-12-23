# test build only: facl() does not take an O_PATH descriptor on FreeBSD
for p in ('source3/modules/vfs_default.c','source3/smbd/files.c','source3/smbd/open.c'):
    L=open(p).read().split('\n'); i=max(k for k,l in enumerate(L[:120]) if l.startswith('#include'))
    d=lambda n: sum(l.startswith('#if') for l in L[:n+1])-sum(l.startswith('#endif') for l in L[:n+1])
    while d(i): i+=1
    L.insert(i+1,'#undef O_PATH'); open(p,'w').write('\n'.join(L)); print(p,i)
