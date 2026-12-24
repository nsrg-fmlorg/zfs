import socket,struct,subprocess,os,random,time,shutil,signal,urllib.request,sys,json
W=os.path.dirname(os.path.abspath(__file__));P=18333;D=W+'/state';S='/tmp/zc.sock'
env=dict(os.environ,AWS_ACCESS_KEY_ID='test',AWS_SECRET_ACCESS_KEY='testsecret')
def ctl(x): return urllib.request.urlopen('http://127.0.0.1:%d/_ctl/%s'%(P,x)).read()
def start(*o,ok=True):
    p=subprocess.Popen([W+'/zcoldd',*o,'-d','1','-t','2','-p','v','-b','bkt','-s',D,'-u','http://127.0.0.1:%d'%P,S],env=env,stderr=open(W+'/log','a'))
    for i in range(100):
        if p.poll() is not None: return None
        try: c=N(); return p,c
        except OSError: time.sleep(.1)
    raise Exception('no start')
class N:
    def __init__(s):
        s.s=socket.socket(socket.AF_UNIX);s.s.connect(S);s.r(18)
        s.s.sendall(struct.pack('>I',3)+b'IHAVEOPT'+struct.pack('>II',7,6)+b'\0'*6)
        while 1:
            m,o,t,l=struct.unpack('>QIII',s.r(20));d=s.r(l)
            if t==3 and d[:2]==b'\0\0': s.size=struct.unpack('>Q',d[2:10])[0]
            if t==1:break
            assert t<1<<31
    def r(s,n):
        b=b''
        while len(b)<n:
            x=s.s.recv(n-len(b))
            if not x: raise OSError('eof')
            b+=x
        return b
    def q(s,t,o=0,l=0,d=b'',f=0):
        s.s.sendall(struct.pack('>IHHQQI',0x25609513,f,t,7,o,l)+d)
        m,e,c=struct.unpack('>IIQ',s.r(16)); assert m==0x67446698
        return (e,s.r(l) if t==0 and not e else None)
B=4096
random.seed(int(sys.argv[1]) if len(sys.argv)>1 else 1)
shutil.rmtree(D,ignore_errors=True);os.mkdir(D)
srv=subprocess.Popen([sys.executable,W+'/fakes3.py',str(P)]);time.sleep(1)
try:
    p,c=start('-c','64M'); assert c.size==64<<20
    NS=c.size//B; m=[bytes(B)]*NS
    maybe={}
    def w(o,n):
        d=os.urandom(n*B); e,_=c.q(1,o*B,n*B,d)
        if e: 
            return e
        for i in range(n): m[o+i]=d[i*B:(i+1)*B]
        return 0
    def rd(o,n):
        e,d=c.q(0,o*B,n*B)
        if e: return e
        for i in range(n):
            assert d[i*B:(i+1)*B]==m[o+i],('mismatch sector',o+i)
        return 0
    def mix(k):
        for _ in range(k):
            o=random.randrange(NS);n=min(random.choice([1,3,32,256,1500]),NS-o);x=random.random()
            if x<.45: assert w(o,n)==0
            elif x<.6:
                assert c.q(random.choice([4,6]),o*B,n*B)[0]==0
                for i in range(n): m[o+i]=bytes(B)
            elif x<.95: assert rd(o,n)==0
            else: assert c.q(3)[0]==0
    def full():
        for o in range(0,NS,2048): assert rd(o,2048)==0,o
    for a in ((1,0,100),(1,4096,100),(0,c.size,4096),(0,c.size-4096,8192),(9,0,4096),(0,2**64-4096,8192)):
        assert c.q(a[0],a[1],a[2],bytes(a[2]) if a[0]==1 else b'')[0]==22,a
    for rnd in range(3):
        mix(300);full(); print('mix',rnd,ctl('count=0'),flush=True)
    c.q(3); p.kill();p.wait(); assert start('-c','64M') is None
    p,c=start(); full(); print('kill+restart ok',flush=True)
    time.sleep(4); full(); print(open(D+'/status').read(),ctl('count=0'))
    p.send_signal(signal.SIGUSR1);time.sleep(5);print(open(D+'/status').read(), subprocess.getoutput('du -k '+D+'/stage'))
    ctl('down=1'); t=time.time(); 
    es=[rd(o,16) for o in range(3000,5000,16)]; print('outage read errors',sum(map(bool,es)),'secs %.1f'%(time.time()-t))
    assert any(es)
    assert rd(0,64)==0 and rd(NS-128,128)==0   # labels
    assert w(5000,64)==0 and rd(5000,64)==0 and c.q(3)[0]==0
    p.terminate();p.wait();p,c=start(); assert rd(0,64)==0 and rd(5000,64)==0; print('start while down ok')
    ctl('down=0');time.sleep(8);full();mix(200);full();print('back ok',ctl('count=0'),flush=True)
    c.q(3);p.kill();p.wait()
    # damaged record
    f=open(D+'/map','r+b');f.seek(4096+512*5+100);f.write(b'x');f.close()
    keep=m[5*1024:6*1024]
    p,c=start();p.send_signal(signal.SIGUSR1);time.sleep(4)
    print('damaged rec',c.q(0,5*1024*B,B)[0]);p.send_signal(signal.SIGUSR1);time.sleep(4)
    e,d=c.q(0,5*1024*B,1024*B);m[5*1024:6*1024]=[d[i*B:(i+1)*B] for i in range(1024)];print('sectors kept',sum(a==b for a,b in zip(keep,m[5*1024:6*1024])))
    full();p.terminate();p.wait()
    # state lost
    shutil.rmtree(D);os.mkdir(D);p,c=start('-R');full();print('recover ok',ctl('count=0'))
    # orphans: everything trimmed
    assert c.q(4,0,c.size)[0]==0; m=[bytes(B)]*NS;full();time.sleep(8);p.send_signal(signal.SIGUSR1);time.sleep(4);print('all trimmed',ctl('count=0'))
    w(8192,1024);p.send_signal(signal.SIGUSR1);time.sleep(4);full();ctl('del=00008.');e,d=c.q(0,8192*B,B);print('lost object reads',e,d[:4].hex());
    c.q(4,8192*B,1024*B)
    m=[bytes(B)]*NS
    p.terminate();p.wait();print('rc',p.returncode)
    # garbage in the map header and in records with valid shape
    for off in (0,8,12,16,24,44):
        s=open(D+'/map','rb').read();f=open(D+'/map','r+b');f.seek(off);f.write(b'\xff\xfe');f.close();assert start() is None,off;open(D+'/map','wb').write(s)
    print('bad headers refused')
finally:
    srv.kill()
    subprocess.run(['pkill','-9','-f',W+'/zcoldd'])
