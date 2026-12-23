# compile command of a file from a verbose waf log, more warnings, base against tip
import re,subprocess,sys,collections
log,src,extra=sys.argv[1],sys.argv[2],sys.argv[3:]
L=[re.sub(r'\x1b\[[0-9;]*m','',l) for l in open(log,errors='replace')]
c=[eval(m.group(1)) for l in L for m in [re.search(r"runner (\[.*\])",l)] if m and any(x.endswith('nfs4_acls.c') and 'test' not in x for x in eval(m.group(1)))][0]
i=[k for k,x in enumerate(c) if x.endswith('nfs4_acls.c')][0]
if 'aix' in src:
    t=open('source3/modules/'+src).read(); src='x'+src; open('source3/modules/'+src,'w').write(t.replace('acl_type_t','aix_acl_type_t').replace('acl_types_list_t','aix_acl_types_list_t'))
c[i]=c[i].replace('nfs4_acls.c',src); o=c.index('-o') if '-o' in c else None
c=[x for x in c if not x.startswith('-Werror')]
r=subprocess.run(c+['-fsyntax-only']+extra,cwd='bin/default',text=True,capture_output=True)
n=collections.Counter(re.sub(r':\d+:\d+:',':',l) for l in r.stderr.split('\n') if src in l and re.search('warning:|error:',l))
print('#',src,'rc',r.returncode)
for k in sorted(n): print(n[k],k)
