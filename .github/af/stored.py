"""stored.py DIR AS: the ACL as stored and the limit, read and set by a client
that knows them (system.nfs4_acl_stored_xdr, only in this test)."""
import os, struct, subprocess, sys
d, AS = sys.argv[1:]
SHOWN, STORED = "system.nfs4_acl_xdr", "system.nfs4_acl_stored_xdr"
LIMITED, SATO, HANA, RW = 0x40000, 2102, 2103, 0x7
bad = 0

def ck(what, got, want):
    global bad
    ok = got == want
    bad += not ok
    print("ok  " if ok else "BAD ", what, got, "" if ok else "expected %s" % (want,))

def get(f, name):
    b = os.getxattr(f, name)
    flags, n = struct.unpack(">II", b[:8])
    return flags, [struct.unpack(">5I", b[8 + i * 20:28 + i * 20]) for i in range(n)]

def put(f, name, flags, aces):
    os.setxattr(f, name, struct.pack(">II", flags, len(aces)) +
                b"".join(struct.pack(">5I", *a) for a in aces))

def acc(uid):
    r = ""
    for c, s in ((["cat"], "r"), (["dd", "of=" + f, "conv=notrunc", "if=/dev/zero", "count=1"], "w")):
        c = c + [f] if s == "r" else c
        r += s if subprocess.run([AS, str(uid), "3101"] + c, capture_output=True).returncode == 0 else ""
    return r or "none"

def named(aces, who):
    return [a[3] & RW for a in aces if a[0] == 0 and a[2] == 0 and a[4] == who]

def new(name):
    global f
    f = os.path.join(d, name)
    open(f, "w").write("a\n")
    os.chown(f, 2101, 3100)
    os.chmod(f, 0o640)
    fl, a = get(f, SHOWN)
    put(f, SHOWN, 0, [(0, 0, 0, RW, SATO)] + a)
    ck(name + ": sato, ACL set", acc(SATO), "rw")
    os.chmod(f, 0o640)
    ck(name + ": sato, chmod 640", acc(SATO), "r")

new("read")
fl, a = get(f, SHOWN)
ck("shown to today's clients", named(a, SATO), [1])
fl, a = get(f, STORED)
ck("stored", (named(a, SATO), fl & LIMITED), ([RW], LIMITED))

new("save")
fl, a = get(f, STORED)
put(f, STORED, fl, a)
ck("saved as stored: sato", acc(SATO), "r")
ck("same again", get(f, STORED), (fl, a))
put(f, STORED, fl, [(0, 0, 0, RW, HANA)] + a)
ck("hana added: hana", acc(HANA), "r")
ck("hana added: sato", acc(SATO), "r")
ck("hana added: owner", acc(2101), "rw")
ck("mode", oct(os.stat(f).st_mode & 0o777), "0o640")
os.chmod(f, 0o660)
ck("chmod 660: sato", acc(SATO), "rw")
ck("chmod 660: hana", acc(HANA), "rw")

# If today's clients were shown the stored ACL, and saved it.
new("control")
fl, a = get(f, STORED)
put(f, SHOWN, 0, a)
ck("control, stored one saved without the limit: sato", acc(SATO), "rw")
print("stored: %d bad" % bad)
sys.exit(bad != 0)
