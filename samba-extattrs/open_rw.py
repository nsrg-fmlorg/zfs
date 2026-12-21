# open_rw.py USER PASSWORD SHARE NAME MASK r|w: SMB2 CREATE of an
# existing file or stream asking for exactly MASK, then one read or
# write.  smbclient's get and put ask for GENERIC-style masks that
# carry the EA bits too, so they cannot tell which bit refused.
import sys
from samba import param, credentials
from samba.samba3 import libsmb_samba_internal as libsmb

user, pw, share, name, mask, op = sys.argv[1:7]
lp = param.LoadParm()
lp.load_default()
lp.set('client min protocol', 'SMB2')
lp.set('client max protocol', 'SMB3')
creds = credentials.Credentials()
creds.guess(lp)
creds.set_username(user)
creds.set_password(pw)
creds.set_kerberos_state(credentials.DONT_USE_KERBEROS)
conn = libsmb.Conn("127.0.0.1", share, lp, creds)
try:
    fnum = conn.create(name, DesiredAccess=int(mask, 16),
                       CreateDisposition=1 if op == 'r' else 3,
                       ShareAccess=7)
except Exception as e:
    print("create", mask, repr(e))
    sys.exit(1)
try:
    if op == 'r':
        print("read", conn.read(fnum, 0, 64))
    else:
        conn.write(fnum, buffer=b"written by " + user.encode(), offset=0)
        print("write ok")
except Exception as e:
    print(op, repr(e))
    sys.exit(1)
conn.close(fnum)
