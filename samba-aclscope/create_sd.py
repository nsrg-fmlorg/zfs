# create_sd.py USER PASSWORD SHARE NAME: SMB2 CREATE of a new file with
# a security descriptor in the create request, as Windows sends when
# an application passes SECURITY_ATTRIBUTES to CreateFile.
import sys
from samba import param, credentials, ndr
from samba.dcerpc import security
from samba.samba3 import libsmb_samba_internal as libsmb

user, pw, share, name = sys.argv[1:5]
lp = param.LoadParm()
lp.load_default()
creds = credentials.Credentials()
creds.guess(lp)
creds.set_username(user)
creds.set_password(pw)
creds.set_kerberos_state(credentials.DONT_USE_KERBEROS)
lp.set('client min protocol', 'SMB2')
lp.set('client max protocol', 'SMB3')
conn = None
for kw in ({}, {"force_smb1": False}, {"sign": False}):
    try:
        conn = libsmb.Conn("127.0.0.1", share, lp, creds, **kw)
        print("conn ok", kw)
        break
    except Exception as e:
        print("conn failed", kw, repr(e))
if conn is None:
    sys.exit(1)
sd = security.descriptor.from_sddl(
    "D:(A;;FA;;;S-1-22-1-2001)(A;;FR;;;S-1-22-1-2002)",
    security.dom_sid("S-1-1-0"))
print("sd", sd.as_sddl())
try:
    r = conn.create_ex(name.replace("/", "\\"),
                       DesiredAccess=0x0012019f,
                       CreateDisposition=2,
                       CreateContexts=[(b"SecD", ndr.ndr_pack(sd))])
    print("create ok", r)
except Exception as e:
    print("create failed", repr(e))
