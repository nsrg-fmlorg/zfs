# open_rw.py USER PASSWORD SHARE NAME MASK r|w: SMB2 CREATE of an
# existing file or stream asking for exactly MASK, then one read or
# write.  smbclient's get and put ask for GENERIC-style masks that
# carry the EA bits too, so they cannot tell which bit refused.
# smbprotocol, not Samba's own libsmb binding: the latter refused to
# connect with NT_STATUS_INVALID_PARAMETER_MIX on the second run.
import sys
import uuid
from smbprotocol.connection import Connection
from smbprotocol.session import Session
from smbprotocol.tree import TreeConnect
from smbprotocol.open import (Open, ImpersonationLevel, CreateDisposition,
                              CreateOptions, ShareAccess)

user, pw, share, name, mask, op = sys.argv[1:7]
conn = Connection(uuid.uuid4(), "127.0.0.1", 445)
conn.connect()
sess = Session(conn, user, pw, require_encryption=False)
sess.connect()
tree = TreeConnect(sess, r"\\127.0.0.1\%s" % share)
tree.connect()
f = Open(tree, name)
try:
    f.create(ImpersonationLevel.Impersonation, int(mask, 16), 0,
             ShareAccess.FILE_SHARE_READ | ShareAccess.FILE_SHARE_WRITE,
             CreateDisposition.FILE_OPEN,
             CreateOptions.FILE_NON_DIRECTORY_FILE)
except Exception as e:
    print("create", mask, repr(e))
    sys.exit(1)
print("create", mask, "ok")
try:
    if op == 'r':
        print("read", f.read(0, 16))
    else:
        f.write(b"by " + user.encode(), 0)
        print("write ok")
except Exception as e:
    print(op, repr(e))
    sys.exit(1)
f.close()
