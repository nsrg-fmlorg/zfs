import sys,threading,urllib.parse,time
from http.server import *
O={};L=threading.Lock();M={'down':0,'max':7}
class H(BaseHTTPRequestHandler):
    protocol_version='HTTP/1.1'
    def log_message(s,*a):pass
    def out(s,c,b=b''):
        s.send_response(c);s.send_header('Content-Length',str(len(b)));s.end_headers()
        if b:s.wfile.write(b)
    def do(s):
        n=int(s.headers.get('Content-Length') or 0);body=s.rfile.read(n) if n else b''
        u=urllib.parse.urlsplit(s.path);p=urllib.parse.unquote(u.path)
        if p.startswith('/_ctl/'):
            k,v=p[6:].split('=');
            if k=='del':
                with L:
                    for x in [x for x in O if v in x]: del O[x]
            elif k=='count': return s.out(200,('%d %d'%(len(O),sum(map(len,O.values())))).encode())
            else: M[k]=int(v)
            return s.out(200)
        if M['down']: return s.out(503,b'<Code>SlowDown</Code>')
        if 'AWS4-HMAC-SHA256' not in (s.headers.get('Authorization') or ''): return s.out(403)
        key=p.split('/',2)[2] if p.count('/')>1 else ''
        if s.command=='PUT':
            with L:
                assert key=='v/volume' or key not in O,'key reused'
                O[key]=body
            return s.out(200)
        if s.command=='DELETE':
            with L:O.pop(key,None)
            return s.out(204)
        if key:
            with L:d=O.get(key)
            if d is None:return s.out(404,b'<Error><Code>NoSuchKey</Code></Error>')
            a,b=map(int,s.headers['Range'][6:].split('-'));return s.out(206,d[a:b+1])
        q=urllib.parse.parse_qs(u.query);pre=q.get('prefix',[''])[0];ct=q.get('continuation-token',[''])[0]
        with L:ks=sorted(k for k in O if k.startswith(pre) and k>ct)
        pg=ks[:M['max']];tr=len(ks)>len(pg)
        x='<R><IsTruncated>%s</IsTruncated>'%('true' if tr else 'false')
        if tr:x+='<NextContinuationToken>%s</NextContinuationToken>'%pg[-1]
        s.out(200,(x+''.join('<Contents><Key>%s</Key></Contents>'%k for k in pg)+'</R>').encode())
    do_GET=do_PUT=do_DELETE=do
ThreadingHTTPServer(('127.0.0.1',int(sys.argv[1])),H).serve_forever()
