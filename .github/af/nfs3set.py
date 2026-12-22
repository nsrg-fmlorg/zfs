# nfs3set.py EXPORT NAME MODE(octal) UID GID: one NFSv3 SETATTR as root that
# sets mode, owner and group together.
import socket,struct,sys,subprocess,random
def port(prog,vers):
    for l in subprocess.run(['rpcinfo','-p','127.0.0.1'],capture_output=True,text=True).stdout.splitlines():
        f=l.split()
        if len(f)>=4 and f[0]==str(prog) and f[1]==str(vers) and f[2]=='tcp': return int(f[3])
    sys.exit('no program %d'%prog)
def op(b): return struct.pack('>I',len(b))+b+b'\0'*(-len(b)%4)
def call(prog,vers,proc,args):
    s=socket.socket()
    for p in random.sample(range(700,1000),200):
        try: s.bind(('127.0.0.1',p)); break
        except OSError: pass
    s.connect(('127.0.0.1',port(prog,vers)))
    cred=struct.pack('>I',0)+op(b'h')+struct.pack('>III',0,0,0)
    m=struct.pack('>IIIIII',1,0,2,prog,vers,proc)+struct.pack('>I',1)+op(cred)+struct.pack('>II',0,0)+args
    s.sendall(struct.pack('>I',0x80000000|len(m))+m)
    d=b''
    def rd(n):
        b=b''
        while len(b)<n:
            c=s.recv(n-len(b))
            if not c: sys.exit('closed')
            b+=c
        return b
    while 1:
        h=struct.unpack('>I',rd(4))[0]; d+=rd(h&0x7fffffff)
        if h>>31: break
    v=struct.unpack('>III',d[:12]); assert v[1:]==(1,0),d
    l=struct.unpack('>I',d[16:20])[0]; o=20+l+(-l%4)
    st=struct.unpack('>I',d[o:o+4])[0]; assert st==0,st
    return d[o+4:]
e,n,mode,uid,gid=sys.argv[1:]
r=call(100005,3,1,op(e.encode())); st,l=struct.unpack('>II',r[:8]); assert st==0,('mnt',st); fh=r[8:8+l]
r=call(100003,3,3,op(fh)+op(n.encode())); st,l=struct.unpack('>II',r[:8]); assert st==0,('lookup',st); fh=r[8:8+l]
r=call(100003,3,2,op(fh)+struct.pack('>IIIIIIIII',1,int(mode,8),1,int(uid),1,int(gid),0,0,0)+struct.pack('>I',0))
print('setattr status',struct.unpack('>I',r[:4])[0])
