# concurrent clients on disjoint areas; overlapping chunks
import threading
exec(open('t.py').read().split("random.seed")[0])
shutil.rmtree(D,ignore_errors=True);os.mkdir(D)
srv=subprocess.Popen([sys.executable,W+'/fakes3.py',str(P)]);time.sleep(1)
bad=[]
try:
    p,c=start('-c','64M','-l','24M');NS=c.size//B
    def one(k,secs):
        try:
            c=N();r=random.Random(k);m={};end=time.time()+secs;fails=0
            mine=[s for s in range(NS//64) if s%8==k]
            while time.time()<end:
                a=r.choice(mine)*64;x=r.random()
                if x<.5:
                    d=os.urandom(64*B);e=c.q(1,a*B,64*B,d)[0]
                    if e: fails+=1;assert e==28,e;time.sleep(.2)
                    else:m[a]=d
                elif x<.65: assert c.q(4,a*B,64*B)[0]==0;m[a]=bytes(64*B)
                elif x<.97:
                    e,d=c.q(0,a*B,64*B);assert e==0,e;assert d==m.get(a,bytes(64*B)),('mismatch',a)
                else: assert c.q(3)[0]==0
            for a in m: assert c.q(0,a*B,64*B)==(0,m[a]),('end',a)
            print(k,'ok fails',fails)
        except BaseException as e: bad.append(repr(e)[:200]);print(k,repr(e)[:200])
    ts=[threading.Thread(target=one,args=(k,25)) for k in range(8)]
    [t.start() for t in ts];[t.join() for t in ts]
    print(open(D+'/status').read(),ctl('count=0'));p.terminate();p.wait();print('rc',p.returncode)
finally: srv.kill()
print('BAD' if bad else 'GOOD')
