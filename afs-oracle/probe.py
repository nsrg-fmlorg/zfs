#!/usr/bin/env python3
#
# Run the same table of operations against an OpenAFS cell and against
# a ZFS dataset with aclscope=directory, and record what each returned,
# down to errno.
#
#   probe.py drive --backend afs|zfs --root DIR --out FILE.json
#   probe.py worker            (started by drive, one per user)
#
# Users: admin (system:administrators / root), alice (owns the files),
# bob (member of the group the ACL names), carol (in no entry).
#
import errno
import fcntl
import json
import os
import subprocess
import sys
import time

USERS = {"admin": 2000, "alice": 2001, "bob": 2002, "carol": 2003}
GROUP, GID = "grp", 3000
SCRIPT = b"#!/bin/sh\nexit 0\n"


def ename(e):
    return errno.errorcode.get(e, str(e))


# --- worker ------------------------------------------------------------------

def tool(argv):
    """Run an ACL tool and turn its message into an errno name."""
    p = subprocess.run(argv, capture_output=True, text=True)
    if p.returncode == 0:
        return "OK"
    msg = (p.stdout + p.stderr).strip()
    for k, v in (("required access", "EACCES"),
                 ("Permission denied", "EACCES"),
                 ("Operation not permitted", "EPERM"),
                 ("not supported", "EOPNOTSUPP"),
                 ("Invalid argument", "EINVAL")):
        if k in msg:
            return v
    return "FAIL:" + msg.splitlines()[-1][:80] if msg else "FAIL"


def lockop(path, oflag, how):
    fd = os.open(path, oflag)
    try:
        if how == "flock_sh":
            fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        elif how == "flock_ex":
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        elif how == "fcntl_rd":
            fcntl.lockf(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        else:
            fcntl.lockf(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    finally:
        os.close(fd)


def do(op, a):
    if op == "stat":
        os.stat(a["f"])
    elif op == "read":
        fd = os.open(a["f"], os.O_RDONLY)
        os.read(fd, 4)
        os.close(fd)
    elif op == "write":
        fd = os.open(a["f"], os.O_WRONLY)
        os.write(fd, b"#")
        os.close(fd)
    elif op == "append":
        fd = os.open(a["f"], os.O_WRONLY | os.O_APPEND)
        os.write(fd, b"\n")
        os.close(fd)
    elif op == "exec":
        subprocess.run([a["f"]], check=True)
    elif op == "readdir":
        os.listdir(a["d"])
    elif op == "create":
        fd = os.open(a["new"], os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
        os.write(fd, b"x")
        os.close(fd)
    elif op == "create_reopen_write":
        fd = os.open(a["new"], os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
        os.close(fd)
        fd = os.open(a["new"], os.O_WRONLY)
        os.write(fd, b"x")
        os.close(fd)
    elif op == "create_reopen_read":
        fd = os.open(a["new"], os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
        os.write(fd, b"x")
        os.close(fd)
        fd = os.open(a["new"], os.O_RDONLY)
        os.read(fd, 1)
        os.close(fd)
    elif op == "mkdir":
        os.mkdir(a["new"])
    elif op == "symlink":
        os.symlink("f", a["new"])
    elif op == "unlink":
        os.unlink(a["f"])
    elif op == "rmdir":
        os.rmdir(a["sub"])
    elif op == "rename_same":
        os.rename(a["f"], a["new"])
    elif op == "rename_cross":
        os.rename(a["f"], a["new2"])
    elif op == "link_same":
        os.link(a["f"], a["new"])
    elif op == "link_cross":
        os.link(a["f"], a["new2"])
    elif op in ("flock_sh", "flock_ex", "fcntl_rd"):
        lockop(a["f"], os.O_RDONLY, op)
    elif op == "fcntl_wr":
        lockop(a["f"], os.O_WRONLY, op)
    elif op == "chmod":
        os.chmod(a["f"], a["mode"] ^ 0o004)
    elif op == "chmod_dir":
        os.chmod(a["sub"], 0o750)
    elif op == "setuid":
        os.chmod(a["f"], a["mode"] | 0o4000)
    elif op == "setgid":
        os.chmod(a["f"], a["mode"] | 0o2000)
    elif op == "chown":
        os.chown(a["f"], USERS["bob"], -1)
    elif op == "chgrp":
        os.chown(a["f"], -1, 4000)
    elif op == "truncate":
        os.truncate(a["f"], 0)
    elif op == "utimes_now":
        os.utime(a["f"], None)
    elif op == "utimes_set":
        os.utime(a["f"], (1000000, 1000000))
    elif op == "setacl":
        return tool(a["argv"])
    elif op == "mode":
        return "%04o" % (os.stat(a["f"]).st_mode & 0o7777)
    elif op == "sh":
        p = subprocess.run(a["argv"], capture_output=True, text=True)
        return {"rc": p.returncode, "out": (p.stdout + p.stderr)[-2000:]}
    else:
        raise ValueError(op)
    return "OK"


def worker():
    for line in sys.stdin:
        m = json.loads(line)
        try:
            r = do(m["op"], m["a"])
        except subprocess.CalledProcessError as e:
            r = "EXIT%d" % e.returncode
        except OSError as e:
            r = ename(e.errno)
            if m.get("stage") and m["op"] in ("flock_sh", "flock_ex",
                                             "fcntl_rd", "fcntl_wr"):
                pass
        except Exception as e:  # noqa: BLE001 - recorded, not hidden
            r = "PY:" + type(e).__name__ + ":" + str(e)[:80]
        sys.stdout.write(json.dumps(r) + "\n")
        sys.stdout.flush()


# --- the two backends ----------------------------------------------------------

class Worker:
    def __init__(self, argv):
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True,
                                  bufsize=1)

    def __call__(self, op, **a):
        self.p.stdin.write(json.dumps({"op": op, "a": a}) + "\n")
        line = self.p.stdout.readline()
        if not line:
            raise RuntimeError("worker died on " + op)
        return json.loads(line)


ME = os.path.abspath(__file__)


class AFS:
    name = "afs"

    def __init__(self, kt, cell, realm):
        self.kt, self.cell, self.realm = kt, cell, realm

    def spawn(self, u):
        inner = ("kinit -k -t %s/%s.keytab %s@%s && aklog -c %s -k %s && "
                 "exec python3 %s worker" %
                 (self.kt, u, u, self.realm, self.cell, self.realm, ME))
        pag = "pagsh.openafs" if os.path.exists("/usr/bin/pagsh.openafs") \
            else "pagsh"
        return Worker(["sudo", "-u", u, "env",
                       "KRB5CCNAME=FILE:%s/cc.%s" % (self.kt, u),
                       pag, "-c", inner])

    def acl_argv(self, d, entries):
        argv = ["fs", "setacl", "-dir", d, "-clear", "-acl",
                "system:administrators", "rlidwka"]
        for who, r in entries:
            argv += [who, r if r else "none"]
        return argv

    def user_acl_argv(self, d):
        return ["fs", "setacl", "-dir", d, "-acl", "carol", "rl"]

    def flush(self, w, paths):
        # Drop every cached status, data and access right of the
        # volume, for all users: the setup ran as alice with all
        # rights, and the cache manager would otherwise answer from
        # what it learned then (2026-12-18, the first run: alice's
        # stat with l alone passed from the cache, failed after a flush).
        for p in paths:
            r = w("sh", argv=["fs", "flushvolume", "-path", p])
            assert r["rc"] == 0, r

    def caller_access(self, w, d):
        return w("sh", argv=["fs", "getcalleraccess", "-path", d])["out"]

    def acl_text(self, w, d):
        out = w("sh", argv=["fs", "listacl", "-path", d])["out"]
        return out.splitlines()[1:]


# AFS right -> FreeBSD setfacl letters (DESIGN.md 2026-12-11, section 3).
# k and A-H have no counterpart in this ZFS; they are dropped.
DIRBITS = {"l": "rxacs", "i": "wp", "d": "D", "a": "C"}
# A file's status (read_attributes) comes from r alone, as CHK_FETCHSTATUS.
FILEBITS = {"l": "c", "r": "rxaRcs", "d": "d", "w": "wpAW"}


def zfs_perms(rights, table):
    s = "".join(table.get(c, "") for c in rights)
    return "".join(sorted(set(s))) or None


class ZFS:
    name = "zfs"

    def spawn(self, u):
        if u == "admin":
            return Worker([sys.executable, ME, "worker"])
        return Worker(["sudo", "-u", u, sys.executable, ME, "worker"])

    def acl_argv(self, d, entries):
        # one shell line: wipe, close the mode, then the AFS-shaped entries
        # chmod first: under aclscope=directory chmod leaves the ACL
        # alone, so a -b after it is what drops everyone@ (2026-12-18,
        # the first run had them the other way round and every
        # directory still listed for everyone).
        #
        # Under aclscope=directory that alone still left everyone@ with
        # r-x on the directory (2026-12-18, the second run), so the
        # group@ and everyone@ entries -b makes are taken out by
        # position too.  owner@ stays; aclscope gives it nothing.
        #
        # 2026-12-21: a directory no longer shows owner@ and group@, so
        # after -b only everyone@ is left to replace by position.  k is
        # kept apart from the ACL, in the zfs.afs_lock system attribute.
        cmds = ["ls -ld %s" % d, "chmod 0700 %s" % d, "ls -ld %s" % d,
                "setfacl -b %s" % d, "ls -ld %s" % d, "getfacl %s" % d,
                "setfacl -a 0 everyone@::allow %s" % d,
                "setfacl -x 1 %s" % d,
                "rmextattr -q system zfs.afs_lock %s || true" % d]
        k = []
        for who, r in entries:
            if "k" in r:
                k.append("group:$(getent group %s | cut -d: -f3)" % who
                         if who == GROUP else "user:$(id -u %s)" % who)
        if k:
            cmds.append('setextattr system zfs.afs_lock "%s" %s' %
                        (" ".join(k), d))
        for who, r in entries:
            tag = "group:" + who if who == GROUP else "user:" + who
            fp = zfs_perms(r, FILEBITS)
            dp = zfs_perms(r, DIRBITS)
            if fp:
                cmds.append("setfacl -a 0 %s:%s:fdi:allow %s" % (tag, fp, d))
            if dp:
                cmds.append("setfacl -a 0 %s:%s:d:allow %s" % (tag, dp, d))
        return ["sh", "-ec", "; ".join(cmds)]

    def user_acl_argv(self, d):
        return ["setfacl", "-a", "0", "user:carol:rxacs:d:allow", d]

    def flush(self, w, paths):
        pass

    def caller_access(self, w, d):
        return ""

    def acl_text(self, w, d):
        out = w("sh", argv=["getfacl", "-q", d])["out"]
        return [x for x in out.splitlines() if not x.startswith("#")]


# --- the table -----------------------------------------------------------------

FILE_OPS = ["stat", "read", "write", "append", "exec", "truncate",
            "utimes_now", "utimes_set", "chmod", "setuid", "setgid",
            "chown", "chgrp", "flock_sh", "flock_ex", "fcntl_rd", "fcntl_wr"]
DIR_OPS = ["readdir", "create", "create_reopen_write", "create_reopen_read",
           "mkdir", "symlink", "unlink", "rmdir", "rename_same",
           "rename_cross", "link_same", "link_cross", "chmod_dir", "setacl"]
# read-only: may share a fixture, and are re-run after a cache flush
SHARED = {"stat", "read", "exec", "readdir", "flock_sh", "flock_ex",
          "fcntl_rd"}

RIGHTS = ["", "l", "rl", "lw", "rlw", "li", "rli", "lid", "lk", "rlk",
          "lwk", "rlwk", "la", "rlidwk", "rlidwka", "lABCDEFGH",
          "rlABCDEFGH"]
MODES = [0o755, 0o644, 0o444, 0o244, 0o055, 0o000]


def cases():
    for subj in ("alice", "bob", "carol", "admin"):
        rs = RIGHTS if subj in ("alice", "bob") else ["", "l", "rlidwka"]
        for r in rs:
            for m in MODES:
                yield subj, r, m


def entry_for(subj, r):
    # alice is named in the ACL; bob and carol and admin meet the group
    # entry (only bob is in it).
    return [("alice", r)] if subj == "alice" else [(GROUP, r)]


def drive(be, root, out):
    W = {u: be.spawn(u) for u in USERS}
    A = W["admin"]
    rows, n = [], 0
    t0 = time.time()

    def fixture(subj, r, m):
        nonlocal n
        n += 1
        base = "%s/c%05d" % (root, n)
        d, d2 = base + "/d", base + "/d2"
        for p in (base, d, d2):
            res = A("mkdir", new=p)
            assert res == "OK", (p, res)
        # alice owns f and sub.  In AFS she makes them herself while d
        # still carries the ACL inherited from the top (alice all); on
        # ZFS root makes them and gives them to her.
        C = W["alice"] if be.name == "afs" else A
        assert C("mkdir", new=d + "/sub") == "OK"
        res = C("sh", argv=["sh", "-c",
                            "printf '#!/bin/sh\\nexit 0\\n' > %s/f" % d])
        assert res["rc"] == 0, res
        if be.name == "afs":
            res = A("sh", argv=be.acl_argv(base, [("system:anyuser", "l")]))
        else:
            # chown before chmod: under aclscope=directory a chown
            # remakes the mode from the file's own ACL (2026-12-18, the
            # first run: every file came out 0644 whatever chmod set).
            for x in (d + "/f", d + "/sub"):
                res = A("sh", argv=["chown", "%d:%d" % (USERS["alice"], GID), x])
                assert res["rc"] == 0, res
            res = A("sh", argv=["setfacl", "-a", "0", "everyone@:rxacs::allow", base])
        assert res["rc"] == 0, res
        res = C("sh", argv=["chmod", "%o" % m, d + "/f"])
        assert res["rc"] == 0, res
        ents = entry_for(subj, r)
        for x in (d, d2, d + "/sub"):
            res = A("sh", argv=be.acl_argv(x, ents))
            assert res["rc"] == 0, (x, res)
        if n == 1:
            print(res["out"], flush=True)
            print(A("sh", argv=["getfacl", d] if be.name == "zfs"
                    else ["fs", "listacl", d])["out"], flush=True)
        assert A("mode", f=d + "/f") == "%04o" % m, (d, m, A("mode", f=d + "/f"))
        return dict(d=d, f=d + "/f", sub=d + "/sub", new=d + "/new",
                    new2=d2 + "/new", mode=m)

    for subj, r, m in cases():
        w = W[subj]
        ops = FILE_OPS + (DIR_OPS if m == 0o644 else [])
        fx = fixture(subj, r, m)
        ca = be.caller_access(w, fx["d"])
        for op in ops:
            if op in SHARED:
                a = fx
            else:
                a = fixture(subj, r, m)
            kw = dict(a)
            if op == "setacl":
                kw["argv"] = be.user_acl_argv(a["d"])
            be.flush(A, [a["d"]])
            res = w(op, **kw)
            row = dict(subject=subj, owner=(subj == "alice"),
                       rights=r, mode="%04o" % m, op=op, result=res)
            if op in SHARED:
                be.flush(A, [a["d"]])
                row["after_flush"] = w(op, **kw)
            if ca:
                row["caller_access"] = ca.strip().splitlines()[-1][:120]
            rows.append(row)
            if op == "mkdir" and res == "OK":
                # SAFSS_MakeDir() copies the parent's access list as it
                # is: does the new directory's ACL equal its parent's?
                acl = [be.acl_text(A, x) for x in (a["d"], a["new"])]
                rows.append(dict(row, op="mkdir_acl",
                                 result="SAME" if acl[0] == acl[1] else
                                 "DIFF", after_flush=None))
        print("%s %-8s %04o %d rows %ds" % (subj, r or "-", m, len(rows),
                                             time.time() - t0), flush=True)
    with open(out, "w") as fp:
        json.dump(dict(backend=be.name, rows=rows), fp, indent=0)


def main():
    if sys.argv[1] == "worker":
        return worker()
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd")
    ap.add_argument("--backend", required=True)
    ap.add_argument("--root", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--kt", default="")
    ap.add_argument("--cell", default="test.afs")
    ap.add_argument("--realm", default="TEST.AFS")
    o = ap.parse_args()
    be = AFS(o.kt, o.cell, o.realm) if o.backend == "afs" else ZFS()
    drive(be, o.root, o.out)


if __name__ == "__main__":
    main()
